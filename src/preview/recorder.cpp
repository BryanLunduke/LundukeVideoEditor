// SPDX-License-Identifier: GPL-3.0-or-later

#include "recorder.hpp"

#include "../engine/av.hpp"
#include "../engine/writer.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#include <glib/gstdio.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace lve {

struct Recorder::Impl {
    AVFormatContext *in = nullptr;
    AVCodecContext *dec = nullptr;
    SwrContext *swr = nullptr;
    int stream = -1;
    std::unique_ptr<Writer> writer;
    std::string path;
    std::vector<std::int16_t> pending;  // interleaved stereo, waiting for a full block
    long long written = 0;

    ~Impl() {
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&in);
    }
};

Recorder::~Recorder() { stop(); }

bool Recorder::start(const Options &o, std::string *error) {
    stop();
    static std::once_flag once;
    std::call_once(once, [] { avdevice_register_all(); });
    auto fail = [&](const std::string &e) {
        if (error)
            *error = e;
        delete impl_;
        impl_ = nullptr;
        return false;
    };
    impl_ = new Impl;
    impl_->path = o.path;
    const AVInputFormat *fmt = av_find_input_format(o.format.c_str());
    if (!fmt)
        return fail("This system has no \"" + o.format + "\" sound input.");
    AVDictionary *opts = nullptr;
    if (o.format == "pulse") {
        av_dict_set(&opts, "sample_rate", "48000", 0);
        av_dict_set(&opts, "channels", "2", 0);
        av_dict_set(&opts, "fragment_size", "4096", 0);  // about 20 ms: a responsive meter
        av_dict_set(&opts, "name", "Lunduke Video Editor", 0);
        av_dict_set(&opts, "stream_name", "Voice-over", 0);
    }
    int ret = avformat_open_input(&impl_->in, o.device.c_str(), fmt, &opts);
    av_dict_free(&opts);
    if (ret < 0)
        return fail("Couldn't open the microphone (" + av_error(ret) + ").");
    if ((ret = avformat_find_stream_info(impl_->in, nullptr)) < 0)
        return fail("Couldn't read the microphone (" + av_error(ret) + ").");
    impl_->stream = av_find_best_stream(impl_->in, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (impl_->stream < 0)
        return fail("The input has no sound.");
    const AVCodecParameters *par = impl_->in->streams[impl_->stream]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec)
        return fail("Can't decode the microphone's sound.");
    impl_->dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(impl_->dec, par);
    if ((ret = avcodec_open2(impl_->dec, codec, nullptr)) < 0)
        return fail("Can't decode the microphone's sound (" + av_error(ret) + ").");
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_layout;
    if (impl_->dec->ch_layout.nb_channels > 0)
        av_channel_layout_copy(&in_layout, &impl_->dec->ch_layout);
    else
        av_channel_layout_default(&in_layout, 2);
    if (in_layout.order == AV_CHANNEL_ORDER_UNSPEC)
        av_channel_layout_default(&in_layout, in_layout.nb_channels);
    ret = swr_alloc_set_opts2(&impl_->swr, &stereo, AV_SAMPLE_FMT_S16, 48000, &in_layout, impl_->dec->sample_fmt,
                              impl_->dec->sample_rate > 0 ? impl_->dec->sample_rate : 48000, 0, nullptr);
    av_channel_layout_uninit(&in_layout);
    if (ret < 0 || swr_init(impl_->swr) < 0)
        return fail("Can't convert the microphone's sound.");
    try {
        WriterOptions wo;
        wo.video = false;
        wo.audio = true;
        wo.audio_codec = "pcm_s16le";
        impl_->writer = std::make_unique<Writer>(o.path, wo);
    } catch (const std::exception &e) {
        return fail(std::string("Can't write the recording: ") + e.what());
    }
    samples_ = 0;
    level_ = 0;
    stop_ = false;
    running_ = true;
    {
        std::lock_guard<std::mutex> lk(error_mutex_);
        error_.clear();
    }
    thread_ = std::thread([this] { run(); });
    return true;
}

void Recorder::run() {
    Impl &m = *impl_;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    std::vector<std::int16_t> conv;
    const int block = 1024;
    auto write_blocks = [&](bool flush) {
        while (m.pending.size() >= std::size_t(2 * block) || (flush && !m.pending.empty())) {
            const int n = std::min<int>(block, int(m.pending.size() / 2));
            FramePtr f = make_frame();
            f->nb_samples = n;
            f->format = m.writer->audio_format();
            f->sample_rate = 48000;
            AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &st);
            av_frame_get_buffer(f.get(), 0);
            std::copy(m.pending.begin(), m.pending.begin() + 2 * n, reinterpret_cast<std::int16_t *>(f->data[0]));
            m.pending.erase(m.pending.begin(), m.pending.begin() + 2 * n);
            f->pts = m.written;
            m.written += n;
            m.writer->audio(f.get());
        }
    };
    auto take = [&](const AVFrame *in) {
        const int out_max = swr_get_out_samples(m.swr, in ? in->nb_samples : 0) + 32;
        conv.resize(std::size_t(out_max) * 2);
        std::uint8_t *dst = reinterpret_cast<std::uint8_t *>(conv.data());
        const int got = swr_convert(m.swr, &dst, out_max, in ? const_cast<const std::uint8_t **>(in->extended_data) : nullptr,
                                    in ? in->nb_samples : 0);
        if (got <= 0)
            return;
        float peak = 0;
        for (int i = 0; i < got * 2; ++i)
            peak = std::max(peak, std::fabs(conv[std::size_t(i)] / 32768.0f));
        float prev = level_.load();
        while (peak > prev && !level_.compare_exchange_weak(prev, peak)) {
        }
        m.pending.insert(m.pending.end(), conv.begin(), conv.begin() + got * 2);
        samples_ += got;
    };
    try {
        while (!stop_) {
            const int ret = av_read_frame(m.in, pkt);
            if (ret == AVERROR(EAGAIN)) {
                g_usleep(2000);
                continue;
            }
            if (ret < 0)
                break;  // the end (a test source) or the device went away
            if (pkt->stream_index == m.stream && avcodec_send_packet(m.dec, pkt) >= 0)
                while (avcodec_receive_frame(m.dec, frame) >= 0) {
                    take(frame);
                    av_frame_unref(frame);
                }
            av_packet_unref(pkt);
            write_blocks(false);
        }
        take(nullptr);
        write_blocks(true);
        m.writer->finish();
    } catch (const std::exception &e) {
        std::lock_guard<std::mutex> lk(error_mutex_);
        error_ = e.what();
    }
    av_frame_free(&frame);
    av_packet_free(&pkt);
    running_ = false;
}

bool Recorder::stop(std::string *error) {
    if (!impl_)
        return false;
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    std::string err;
    {
        std::lock_guard<std::mutex> lk(error_mutex_);
        err = error_;
    }
    const bool ok = err.empty() && samples_ > 0;
    if (!ok) {
        impl_->writer.reset();
        g_remove(impl_->path.c_str());
        if (err.empty())
            err = "Nothing was recorded.";
    }
    if (error)
        *error = err;
    delete impl_;
    impl_ = nullptr;
    running_ = false;
    return ok;
}

float Recorder::take_level() { return level_.exchange(0); }

}  // namespace lve
