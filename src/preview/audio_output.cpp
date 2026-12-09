// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_output.hpp"

extern "C" {
#include <libavdevice/avdevice.h>
}

#include <algorithm>
#include <cstring>
#include <mutex>

namespace lve {

AudioOutput::~AudioOutput() { close(); }

bool AudioOutput::open(std::string *error, const char *stream) {
    close();
    static std::once_flag once;
    std::call_once(once, [] { avdevice_register_all(); });
    const AVOutputFormat *of = av_guess_format("pulse", nullptr, nullptr);
    if (!of) {
        if (error)
            *error = "FFmpeg has no PulseAudio output";
        return false;
    }
    int ret = avformat_alloc_output_context2(&ctx_, of, nullptr, nullptr);
    if (ret < 0) {
        if (error)
            *error = av_error(ret);
        ctx_ = nullptr;
        return false;
    }
    AVStream *st = avformat_new_stream(ctx_, nullptr);
    st->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id = AV_CODEC_ID_PCM_F32LE;
    st->codecpar->format = AV_SAMPLE_FMT_FLT;
    st->codecpar->sample_rate = 48000;
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    av_channel_layout_copy(&st->codecpar->ch_layout, &stereo);
    st->time_base = AVRational{1, 48000};
    AVDictionary *opts = nullptr;
    av_dict_set(&opts, "name", "Lunduke Video Editor", 0);
    av_dict_set(&opts, "stream_name", stream, 0);
    av_dict_set(&opts, "buffer_duration", "80", 0);  // ms: low latency, no crackle
    // Start playing as soon as data arrives instead of waiting for the
    // server's pre-buffer (which can delay the start by a second).
    av_dict_set(&opts, "prebuf", "1", 0);
    ret = avformat_write_header(ctx_, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        if (error)
            *error = av_error(ret);
        avformat_free_context(ctx_);
        ctx_ = nullptr;
        return false;
    }
    pkt_ = av_packet_alloc();
    written_ = 0;
    return true;
}

void AudioOutput::close() {
    if (ctx_) {
        av_write_trailer(ctx_);
        avformat_free_context(ctx_);
        ctx_ = nullptr;
    }
    av_packet_free(&pkt_);
    written_ = 0;
}

bool AudioOutput::write(const float *samples, int n) {
    if (!ctx_)
        return false;
    const int bytes = n * 2 * int(sizeof(float));
    if (av_new_packet(pkt_, bytes) < 0)
        return false;
    std::memcpy(pkt_->data, samples, std::size_t(bytes));
    // The pulse muxer sets the stream time base itself (microseconds) in
    // write_header, and reports its timestamp in that base.
    const AVRational tb = ctx_->streams[0]->time_base;
    pkt_->pts = pkt_->dts = av_rescale_q(written_, AVRational{1, 48000}, tb);
    pkt_->duration = av_rescale_q(written_ + n, AVRational{1, 48000}, tb) - pkt_->pts;
    pkt_->stream_index = 0;
    const int ret = av_write_frame(ctx_, pkt_);
    av_packet_unref(pkt_);
    if (ret < 0)
        return false;
    written_ += n;
    return true;
}

std::int64_t AudioOutput::played() const {
    if (!ctx_)
        return 0;
    int64_t dts = 0, wall = 0;
    if (av_get_output_timestamp(ctx_, 0, &dts, &wall) < 0)
        return written_;
    const std::int64_t samples = av_rescale_q(dts, ctx_->streams[0]->time_base, AVRational{1, 48000});
    return std::max<int64_t>(0, std::min<int64_t>(samples, written_));
}

}  // namespace lve
