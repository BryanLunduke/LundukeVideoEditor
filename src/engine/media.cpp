// SPDX-License-Identifier: GPL-3.0-or-later

#include "media.hpp"

#include <algorithm>
#include <cstring>

namespace lve {

namespace {

void open_input(const std::string &path, AVFormatContext **fmt) {
    check(avformat_open_input(fmt, path.c_str(), nullptr, nullptr), "open " + path);
    check(avformat_find_stream_info(*fmt, nullptr), "probe " + path);
}

AVCodecContext *open_decoder(AVStream *st, int threads) {
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec)
        throw AvError("no decoder for stream");
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    check(avcodec_parameters_to_context(ctx, st->codecpar), "decoder params");
    ctx->thread_count = threads;
    ctx->pkt_timebase = st->time_base;
    check(avcodec_open2(ctx, codec, nullptr), "open decoder");
    return ctx;
}

}  // namespace

// ---------------------------------------------------------------- video

VideoSource::VideoSource(const std::string &path, int threads) {
    open_input(path, &fmt_);
    stream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_ < 0)
        throw AvError("no video stream in " + path, stream_);
    for (unsigned i = 0; i < fmt_->nb_streams; ++i)
        if (int(i) != stream_)
            fmt_->streams[i]->discard = AVDISCARD_ALL;
    dec_ = open_decoder(fmt_->streams[stream_], threads);
    pkt_ = av_packet_alloc();
}

VideoSource::~VideoSource() {
    av_packet_free(&pkt_);
    avcodec_free_context(&dec_);
    avformat_close_input(&fmt_);
}

AVRational VideoSource::sar() const {
    AVRational r = av_guess_sample_aspect_ratio(fmt_, fmt_->streams[stream_], nullptr);
    if (r.num <= 0 || r.den <= 0)
        r = AVRational{1, 1};
    return r;
}

Micros VideoSource::duration() const {
    const AVStream *st = fmt_->streams[stream_];
    if (st->duration > 0)
        return av_rescale_q(st->duration, st->time_base, AVRational{1, 1000000});
    return fmt_->duration > 0 ? fmt_->duration : 0;
}

Micros VideoSource::pts_of(const AVFrame *f) const {
    std::int64_t ts = f->best_effort_timestamp;
    if (ts == AV_NOPTS_VALUE)
        ts = f->pts;
    if (ts == AV_NOPTS_VALUE)
        return 0;
    const AVStream *st = fmt_->streams[stream_];
    Micros t = av_rescale_q(ts, st->time_base, AVRational{1, 1000000});
    if (st->start_time != AV_NOPTS_VALUE)
        t -= av_rescale_q(st->start_time, st->time_base, AVRational{1, 1000000});
    return t;
}

bool VideoSource::decode_next(AVFrame *out) {
    for (;;) {
        int ret = avcodec_receive_frame(dec_, out);
        if (ret == 0) {
            ++decoded_;
            return true;
        }
        if (ret == AVERROR_EOF)
            return false;
        if (ret != AVERROR(EAGAIN))
            throw AvError("decode", ret);
        if (eof_)
            return false;
        ret = av_read_frame(fmt_, pkt_);
        if (ret < 0) {
            eof_ = true;
            avcodec_send_packet(dec_, nullptr);
            continue;
        }
        if (pkt_->stream_index == stream_) {
            ret = avcodec_send_packet(dec_, pkt_);
            if (ret < 0 && ret != AVERROR(EAGAIN))
                throw AvError("decode packet", ret);
        }
        av_packet_unref(pkt_);
    }
}

void VideoSource::seek(Micros t) {
    ++seeks_;
    const AVStream *st = fmt_->streams[stream_];
    std::int64_t ts = av_rescale_q(t, AVRational{1, 1000000}, st->time_base);
    if (st->start_time != AV_NOPTS_VALUE)
        ts += st->start_time;
    av_seek_frame(fmt_, stream_, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(dec_);
    eof_ = false;
    cur_.reset();
    next_.reset();
    cur_pts_ = next_pts_ = INT64_MIN;
}

const AVFrame *VideoSource::frame_at(Micros t) {
    // Already showing it.
    if (cur_ && t >= cur_pts_ && (!next_ || t < next_pts_))
        return cur_.get();
    // Far away, or backwards: seek. Close ahead: decode forward, which is
    // much cheaper than a seek on long-GOP files.
    const Micros ahead_limit = 2 * kSecond;
    if (!cur_ || t < cur_pts_ || t > cur_pts_ + ahead_limit)
        seek(t);

    for (;;) {
        if (!next_) {
            FramePtr f = make_frame();
            if (!decode_next(f.get()))
                break;  // end of file: hold the last frame
            next_pts_ = pts_of(f.get());
            next_ = std::move(f);
        }
        if (next_pts_ > t && cur_)
            break;
        cur_ = std::move(next_);
        cur_pts_ = next_pts_;
        next_.reset();
        if (cur_pts_ > t)
            break;  // the first frame after a seek is already past t
    }
    return cur_.get();
}

// ---------------------------------------------------------------- audio

AudioSource::AudioSource(const std::string &path) {
    open_input(path, &fmt_);
    stream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (stream_ < 0)
        throw AvError("no audio stream in " + path, stream_);
    for (unsigned i = 0; i < fmt_->nb_streams; ++i)
        if (int(i) != stream_)
            fmt_->streams[i]->discard = AVDISCARD_ALL;
    dec_ = open_decoder(fmt_->streams[stream_], 1);
    pkt_ = av_packet_alloc();
    frame_ = av_frame_alloc();

    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    check(swr_alloc_set_opts2(&swr_, &stereo, AV_SAMPLE_FMT_FLT, kRate, &dec_->ch_layout, dec_->sample_fmt,
                              dec_->sample_rate, 0, nullptr),
          "resampler");
    check(swr_init(swr_), "resampler init");
}

AudioSource::~AudioSource() {
    swr_free(&swr_);
    av_frame_free(&frame_);
    av_packet_free(&pkt_);
    avcodec_free_context(&dec_);
    avformat_close_input(&fmt_);
}

void AudioSource::seek(std::int64_t sample) {
    ++seeks_;
    const AVStream *st = fmt_->streams[stream_];
    std::int64_t ts = av_rescale_q(sample, AVRational{1, kRate}, st->time_base);
    if (st->start_time != AV_NOPTS_VALUE)
        ts += st->start_time;
    av_seek_frame(fmt_, stream_, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(dec_);
    swr_close(swr_);
    swr_init(swr_);
    eof_ = false;
    fifo_.clear();
    positioned_ = false;
}

bool AudioSource::decode_more() {
    for (;;) {
        int ret = avcodec_receive_frame(dec_, frame_);
        if (ret == 0) {
            if (!positioned_) {
                const AVStream *st = fmt_->streams[stream_];
                std::int64_t ts = frame_->best_effort_timestamp;
                if (ts == AV_NOPTS_VALUE)
                    ts = 0;
                if (st->start_time != AV_NOPTS_VALUE)
                    ts -= st->start_time;
                fifo_start_ = av_rescale_q(ts, st->time_base, AVRational{1, kRate});
                positioned_ = true;
            }
            const int max_out = swr_get_out_samples(swr_, frame_->nb_samples);
            const std::size_t old = fifo_.size();
            fifo_.resize(old + std::size_t(max_out) * 2);
            std::uint8_t *dst = reinterpret_cast<std::uint8_t *>(fifo_.data() + old);
            const int got = swr_convert(swr_, &dst, max_out, const_cast<const std::uint8_t **>(frame_->extended_data),
                                        frame_->nb_samples);
            fifo_.resize(old + std::size_t(std::max(got, 0)) * 2);
            av_frame_unref(frame_);
            return true;
        }
        if (ret == AVERROR_EOF)
            return false;
        if (ret != AVERROR(EAGAIN))
            throw AvError("audio decode", ret);
        if (eof_)
            return false;
        ret = av_read_frame(fmt_, pkt_);
        if (ret < 0) {
            eof_ = true;
            avcodec_send_packet(dec_, nullptr);
            continue;
        }
        if (pkt_->stream_index == stream_)
            avcodec_send_packet(dec_, pkt_);
        av_packet_unref(pkt_);
    }
}

void AudioSource::read(Micros t, int n, float *out) {
    const std::int64_t want = av_rescale(t, kRate, kSecond);
    const std::int64_t have_end = fifo_start_ + std::int64_t(fifo_.size() / 2);
    if (!positioned_ || want < fifo_start_ || want > have_end + kRate)
        seek(want);
    for (;;) {
        const std::int64_t end = fifo_start_ + std::int64_t(fifo_.size() / 2);
        if (positioned_ && end >= want + n)
            break;
        if (!decode_more())
            break;
    }
    // Drop what is before `want`.
    if (positioned_ && want > fifo_start_) {
        const std::size_t drop = std::min<std::size_t>(fifo_.size(), std::size_t(want - fifo_start_) * 2);
        fifo_.erase(fifo_.begin(), fifo_.begin() + std::ptrdiff_t(drop));
        fifo_start_ += std::int64_t(drop / 2);
    }
    std::memset(out, 0, sizeof(float) * std::size_t(n) * 2);
    if (!positioned_)
        return;
    // fifo_start_ can be a little after want right after a seek (pre-roll).
    const std::int64_t lead = std::max<std::int64_t>(0, fifo_start_ - want);
    const std::int64_t avail = std::int64_t(fifo_.size() / 2);
    const std::int64_t count = std::max<std::int64_t>(0, std::min<std::int64_t>(n - lead, avail));
    std::memcpy(out + lead * 2, fifo_.data(), sizeof(float) * std::size_t(count) * 2);
}

}  // namespace lve
