// SPDX-License-Identifier: GPL-3.0-or-later

#include "media.hpp"

extern "C" {
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace lve {

namespace {

void open_input(const std::string &path, AVFormatContext **fmt) {
    check(open_media_input(fmt, path), "open " + path);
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

bool hw_decode_wanted() {
    if (const char *off = std::getenv("LVE_HW_DECODE"); off && *off == '0')
        return false;
    return true;
}

std::string vaapi_device_path() {
    if (const char *env = std::getenv("LVE_VAAPI_DEVICE"); env && *env)
        return env;
    return "/dev/dri/renderD128";
}

}  // namespace

int stream_rotation(const AVStream *st) {
    if (!st || !st->codecpar)
        return 0;
    const AVPacketSideData *sd = av_packet_side_data_get(st->codecpar->coded_side_data,
                                                         st->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (!sd || sd->size < 9 * sizeof(std::int32_t))
        return 0;
    const double ccw = av_display_rotation_get(reinterpret_cast<const std::int32_t *>(sd->data));
    if (std::isnan(ccw))
        return 0;
    int cw = -int(std::lround(ccw));
    cw = ((cw % 360) + 360) % 360;
    // Only quarter turns; anything else is left alone.
    cw = int(std::lround(cw / 90.0)) * 90 % 360;
    return cw;
}

// ---------------------------------------------------------------- video

AVPixelFormat VideoSource::hw_get_format(AVCodecContext *ctx, const AVPixelFormat *fmts) {
    const auto want = AVPixelFormat(reinterpret_cast<std::intptr_t>(ctx->opaque));
    for (const AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == want)
            return *p;
    return fmts[0];
}

bool VideoSource::open_hardware() {
    if (!hw_decode_wanted() || !dec_)
        return false;
    const AVCodec *codec = dec_->codec;
    if (!codec)
        return false;
    AVPixelFormat hw = AV_PIX_FMT_NONE;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg)
            break;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == AV_HWDEVICE_TYPE_VAAPI) {
            hw = cfg->pix_fmt;
            break;
        }
    }
    if (hw == AV_PIX_FMT_NONE)
        return false;
    if (access(vaapi_device_path().c_str(), R_OK) != 0)
        return false;
    if (av_hwdevice_ctx_create(&hw_device_, AV_HWDEVICE_TYPE_VAAPI, vaapi_device_path().c_str(), nullptr, 0) < 0) {
        hw_device_ = nullptr;
        return false;
    }
    hw_pix_fmt_ = hw;
    dec_->hw_device_ctx = av_buffer_ref(hw_device_);
    dec_->opaque = reinterpret_cast<void *>(static_cast<std::intptr_t>(hw));
    dec_->get_format = hw_get_format;
    return true;
}

bool VideoSource::download_hw(AVFrame *hw, AVFrame *sw) {
    if (!hw || !sw)
        return false;
    av_frame_unref(sw);
    if (av_hwframe_transfer_data(sw, hw, 0) < 0)
        return false;
    av_frame_copy_props(sw, hw);
    return sw->width > 0 && sw->height > 0;
}

VideoSource::VideoSource(const std::string &path, int threads, bool slice_threads) {
    open_input(path, &fmt_);
    stream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_ < 0)
        throw AvError("no video stream in " + path, stream_);
    for (unsigned i = 0; i < fmt_->nb_streams; ++i)
        if (int(i) != stream_)
            fmt_->streams[i]->discard = AVDISCARD_ALL;
    AVStream *st = fmt_->streams[stream_];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec)
        throw AvError("no decoder for stream");
    dec_ = avcodec_alloc_context3(codec);
    check(avcodec_parameters_to_context(dec_, st->codecpar), "decoder params");
    dec_->thread_count = threads;
    if (slice_threads)
        dec_->thread_type = FF_THREAD_SLICE;
    dec_->pkt_timebase = st->time_base;
    const bool want_hw = open_hardware();
    int opened = avcodec_open2(dec_, codec, nullptr);
    if (opened < 0 && want_hw) {
        // VA-API would not open this codec/profile: software instead.
        avcodec_free_context(&dec_);
        av_buffer_unref(&hw_device_);
        hw_pix_fmt_ = AV_PIX_FMT_NONE;
        dec_ = avcodec_alloc_context3(codec);
        check(avcodec_parameters_to_context(dec_, st->codecpar), "decoder params");
        dec_->thread_count = threads;
        if (slice_threads)
            dec_->thread_type = FF_THREAD_SLICE;
        dec_->pkt_timebase = st->time_base;
        opened = avcodec_open2(dec_, codec, nullptr);
    }
    check(opened, "open decoder");
    sw_pix_fmt_ = dec_->sw_pix_fmt != AV_PIX_FMT_NONE ? dec_->sw_pix_fmt : AVPixelFormat(st->codecpar->format);
    if (sw_pix_fmt_ == AV_PIX_FMT_NONE)
        sw_pix_fmt_ = dec_->pix_fmt;
    pkt_ = av_packet_alloc();
    rotation_ = stream_rotation(st);
    const AVRational fr = frame_rate();
    if (fr.num > 0 && fr.den > 0)
        frame_dur_ = std::max<Micros>(1000, av_rescale(kSecond, fr.den, fr.num));
}

void VideoSource::set_frame_cache_bytes(std::size_t bytes) {
    cache_budget_ = bytes;
    while (!cache_.empty() && cache_bytes_ > cache_budget_) {
        auto oldest = cache_.begin();
        for (auto it = cache_.begin(); it != cache_.end(); ++it)
            if (it->second.tick < oldest->second.tick)
                oldest = it;
        cache_bytes_ -= std::size_t(std::max(
            0, av_image_get_buffer_size(AVPixelFormat(oldest->second.frame->format), oldest->second.frame->width,
                                        oldest->second.frame->height, 1)));
        cache_.erase(oldest);
    }
}

void VideoSource::set_shared_cache(SharedFrameCache *cache) {
    if (shared_ && shared_ != cache)
        shared_->drop(this);
    shared_ = cache;
}

void VideoSource::set_cache_preview_size(int w, int h) {
    cache_pw_ = w;
    cache_ph_ = h;
}

void VideoSource::remember(const FramePtr &f, Micros pts) {
    if (!f)
        return;
    if (skip_until_ != INT64_MIN && pts < skip_until_)
        return;  // skipped non-reference pictures leave holes; don't cache them
    FramePtr scaled;
    const AVFrame *stored = f.get();
    if (cache_pw_ > 0 && cache_ph_ > 0 && (f->width > cache_pw_ || f->height > cache_ph_)) {
        FramePtr small = make_frame();
        small->width = std::max(2, cache_pw_ & ~1);
        small->height = std::max(2, cache_ph_ & ~1);
        small->format = f->format;
        if (av_frame_get_buffer(small.get(), 0) >= 0) {
            cache_sws_ = sws_getCachedContext(cache_sws_, f->width, f->height, AVPixelFormat(f->format), small->width,
                                              small->height, AVPixelFormat(f->format), SWS_FAST_BILINEAR, nullptr,
                                              nullptr, nullptr);
            if (cache_sws_) {
                sws_scale(cache_sws_, f->data, f->linesize, 0, f->height, small->data, small->linesize);
                av_frame_copy_props(small.get(), f.get());
                scaled = std::move(small);
                stored = scaled.get();
            }
        }
    }
    if (shared_) {
        shared_->store(this, pts, pts + frame_dur_, stored);
        return;
    }
    if (!cache_budget_)
        return;
    const std::size_t b =
        std::size_t(std::max(0, av_image_get_buffer_size(AVPixelFormat(stored->format), stored->width, stored->height, 1)));
    if (b > cache_budget_)
        return;
    auto prev = cache_.lower_bound(pts);
    if (prev != cache_.begin()) {
        --prev;
        if (prev->second.next_pts == INT64_MIN || prev->second.next_pts > pts)
            prev->second.next_pts = pts;
    }
    Cached c;
    c.pts = pts;
    c.next_pts = pts + frame_dur_;
    c.frame = scaled ? std::move(scaled) : ref_frame(f.get());
    c.tick = ++cache_tick_;
    auto it = cache_.find(pts);
    if (it != cache_.end()) {
        cache_bytes_ -= std::size_t(std::max(
            0, av_image_get_buffer_size(AVPixelFormat(it->second.frame->format), it->second.frame->width,
                                        it->second.frame->height, 1)));
        it->second = std::move(c);
    } else {
        cache_.emplace(pts, std::move(c));
    }
    cache_bytes_ += b;
    set_frame_cache_bytes(cache_budget_);
}

const AVFrame *VideoSource::ring_at(Micros t) const {
    if (reverse_ring_.empty())
        return nullptr;
    const Cached *best = nullptr;
    for (const auto &c : reverse_ring_) {
        if (c.pts <= t && (!best || c.pts > best->pts))
            best = &c;
    }
    if (!best)
        return nullptr;
    if (best->next_pts != INT64_MIN && t >= best->next_pts)
        return nullptr;
    return best->frame.get();
}

void VideoSource::fill_reverse_gop(Micros t) {
    ++gop_fills_;
    seek(t, true);
    reverse_ring_.clear();
    Micros last = INT64_MIN;
    FramePtr prev;
    int n = 0;
    for (;;) {
        FramePtr f = make_frame();
        if (!decode_next(f.get()))
            break;
        const Micros pts = pts_of(f.get());
        if (prev) {
            Cached c;
            c.pts = last;
            c.next_pts = pts;
            c.frame = std::move(prev);
            reverse_ring_.push_back(std::move(c));
            remember(reverse_ring_.back().frame, last);
        }
        last = pts;
        prev = std::move(f);
        ++n;
        const bool past = pts > t + std::max<Micros>(frame_dur_, 1000);
        const bool key = prev->pict_type == AV_PICTURE_TYPE_I && pts > t;
        if ((past && (key || n >= int(kReverseRing))) || n >= int(kReverseRing) + 8)
            break;
        if (pts > t + 2 * kSecond)
            break;
    }
    if (prev) {
        Cached c;
        c.pts = last;
        c.next_pts = last + frame_dur_;
        c.frame = std::move(prev);
        reverse_ring_.push_back(std::move(c));
        remember(reverse_ring_.back().frame, last);
    }
    // B-frames arrive out of display order: next_pts must follow PTS, not decode order.
    std::sort(reverse_ring_.begin(), reverse_ring_.end(),
              [](const Cached &a, const Cached &b) { return a.pts < b.pts; });
    for (std::size_t i = 0; i + 1 < reverse_ring_.size(); ++i)
        reverse_ring_[i].next_pts = reverse_ring_[i + 1].pts;
    while (reverse_ring_.size() > kReverseRing)
        reverse_ring_.pop_front();
    if (const AVFrame *hit = ring_at(t)) {
        cur_ = ref_frame(hit);
        cur_pts_ = pts_of(hit);
        for (const auto &c : reverse_ring_) {
            if (c.pts <= t && (c.next_pts == INT64_MIN || t < c.next_pts)) {
                cur_pts_ = c.pts;
                break;
            }
        }
    }
    next_.reset();
    next_pts_ = INT64_MIN;
    decoder_stale_ = true;
}

const AVFrame *VideoSource::cached_at(Micros t) const {
    if (const AVFrame *r = ring_at(t))
        return r;
    if (shared_) {
        shared_hit_ = shared_->lookup(this, t);
        return shared_hit_.get();
    }
    if (cache_.empty())
        return nullptr;
    auto it = cache_.upper_bound(t);
    if (it == cache_.begin())
        return nullptr;
    --it;
    if (it->second.next_pts != INT64_MIN && t >= it->second.next_pts)
        return nullptr;
    return it->second.frame.get();
}

VideoSource::~VideoSource() {
    if (shared_)
        shared_->drop(this);
    sws_freeContext(cache_sws_);
    avfilter_graph_free(&rot_graph_);
    av_packet_free(&pkt_);
    avcodec_free_context(&dec_);
    av_buffer_unref(&hw_device_);
    avformat_close_input(&fmt_);
}

AVRational VideoSource::sar() const {
    AVRational r = av_guess_sample_aspect_ratio(fmt_, fmt_->streams[stream_], nullptr);
    if (r.num <= 0 || r.den <= 0)
        r = AVRational{1, 1};
    if (quarter_turn())
        std::swap(r.num, r.den);
    return r;
}

const AVFrame *VideoSource::frame_at(Micros t) { return upright(decoded_at(t)); }

void VideoSource::set_draft(bool on) {
    dec_->skip_loop_filter = on ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
    if (on)
        dec_->flags2 |= AV_CODEC_FLAG2_FAST;
    else
        dec_->flags2 &= ~AV_CODEC_FLAG2_FAST;
}

const AVFrame *VideoSource::key_frame_at(Micros t, Micros *pts, bool keep_decoder) {
    seek(t, true);
    FramePtr f = make_frame();
    bool got = false;
    if (keep_decoder) {
        // Round 2: decode the first picture after the backward seek (the
        // keyframe) and leave the decoder ready to walk forward to t.
        got = decode_next(f.get());
    } else {
        // Perf round 1 (item 1): send only the key packet and drain: one
        // picture decoded, not a GOP. Thumbnails take this path.
        for (int tries = 0; tries < 2000 && !got; ++tries) {
            if (av_read_frame(fmt_, pkt_) < 0)
                break;
            const bool key = pkt_->stream_index == stream_ && (pkt_->flags & AV_PKT_FLAG_KEY);
            if (key && avcodec_send_packet(dec_, pkt_) >= 0) {
                avcodec_send_packet(dec_, nullptr);
                got = avcodec_receive_frame(dec_, f.get()) == 0;
                if (got && hw_pix_fmt_ != AV_PIX_FMT_NONE && f->format == hw_pix_fmt_) {
                    if (!hw_sw_)
                        hw_sw_ = make_frame();
                    if (download_hw(f.get(), hw_sw_.get())) {
                        av_frame_unref(f.get());
                        av_frame_ref(f.get(), hw_sw_.get());
                    }
                }
            }
            av_packet_unref(pkt_);
            if (key)
                break;
        }
        avcodec_flush_buffers(dec_);
        cur_.reset();
        next_.reset();
        cur_pts_ = next_pts_ = INT64_MIN;
        if (got)
            ++decoded_;
    }
    if (!got) {
        const AVFrame *e = frame_at(t);
        if (pts)
            *pts = cur_pts_;
        return e;
    }
    key_ = std::move(f);
    if (keep_decoder) {
        cur_ = ref_frame(key_.get());
        cur_pts_ = pts_of(cur_.get());
        next_.reset();
        next_pts_ = INT64_MIN;
        remember(cur_, cur_pts_);
    }
    if (pts)
        *pts = pts_of(key_.get());
    rotated_from_ = nullptr;
    return upright(key_.get());
}

const AVFrame *VideoSource::next_frame() {
    if (!cur_)
        return nullptr;
    if (!next_) {
        FramePtr f = make_frame();
        if (!decode_next(f.get()))
            return nullptr;
        next_pts_ = pts_of(f.get());
        next_ = std::move(f);
    }
    cur_ = std::move(next_);
    cur_pts_ = next_pts_;
    next_.reset();
    remember(cur_, cur_pts_);
    return upright(cur_.get());
}

ColourTags VideoSource::colour() const {
    const AVCodecParameters *cp = fmt_->streams[stream_]->codecpar;
    ColourTags t;
    t.matrix = cp->color_space != AVCOL_SPC_UNSPECIFIED ? cp->color_space : dec_->colorspace;
    t.range = cp->color_range != AVCOL_RANGE_UNSPECIFIED ? cp->color_range : dec_->color_range;
    t.primaries = cp->color_primaries != AVCOL_PRI_UNSPECIFIED ? cp->color_primaries : dec_->color_primaries;
    t.trc = cp->color_trc != AVCOL_TRC_UNSPECIFIED ? cp->color_trc : dec_->color_trc;
    return t;
}

AVFieldOrder VideoSource::field_order() const { return fmt_->streams[stream_]->codecpar->field_order; }

AVRational VideoSource::frame_rate() const {
    const AVStream *st = fmt_->streams[stream_];
    AVRational r = st->avg_frame_rate;
    if (r.num <= 0 || r.den <= 0)
        r = st->r_frame_rate;
    if (r.num <= 0 || r.den <= 0)
        r = AVRational{0, 1};
    return r;
}

FramePtr VideoSource::rotate_direct(const AVFrame *f) {
    if (!f || !rotation_)
        return {};
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(AVPixelFormat(f->format));
    if (!desc || (desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
        return {};
    const int sw = f->width, sh = f->height;
    const int dw = quarter_turn() ? sh : sw;
    const int dh = quarter_turn() ? sw : sh;
    FramePtr out = make_frame();
    out->width = dw;
    out->height = dh;
    out->format = f->format;
    if (av_frame_get_buffer(out.get(), 32) < 0)
        return {};
    av_frame_copy_props(out.get(), f);
    const int planes = av_pix_fmt_count_planes(AVPixelFormat(f->format));
    for (int p = 0; p < planes; ++p) {
        const int sx = (p == 1 || p == 2) ? desc->log2_chroma_w : 0;
        const int sy = (p == 1 || p == 2) ? desc->log2_chroma_h : 0;
        const int pw = std::max(1, sw >> sx), ph = std::max(1, sh >> sy);
        const int step = std::max(1, desc->comp[std::min(p, desc->nb_components - 1)].step);
        for (int y = 0; y < ph; ++y) {
            const std::uint8_t *src = f->data[p] + std::ptrdiff_t(y) * f->linesize[p];
            for (int x = 0; x < pw; ++x) {
                int dx = x, dy = y;
                if (rotation_ == 180) {
                    dx = pw - 1 - x;
                    dy = ph - 1 - y;
                } else if (rotation_ == 90) {
                    dx = ph - 1 - y;
                    dy = x;
                } else if (rotation_ == 270) {
                    dx = y;
                    dy = pw - 1 - x;
                }
                std::memcpy(out->data[p] + std::ptrdiff_t(dy) * out->linesize[p] + dx * step, src + x * step,
                            std::size_t(step));
            }
        }
    }
    return out;
}

const AVFrame *VideoSource::upright(const AVFrame *f) {
    if (!rotation_ || !f)
        return f;
    if (f == rotated_from_ && cur_pts_ == rotated_pts_ && rotated_)
        return rotated_.get();
    if (FramePtr direct = rotate_direct(f)) {
        rotated_ = std::move(direct);
        rotated_from_ = f;
        rotated_pts_ = cur_pts_;
        return rotated_.get();
    }
    if (!rot_graph_ || f->width != rot_w_ || f->height != rot_h_ || f->format != rot_fmt_) {
        avfilter_graph_free(&rot_graph_);
        rot_graph_ = avfilter_graph_alloc();
        const AVStream *st = fmt_->streams[stream_];
        AVRational sar = av_guess_sample_aspect_ratio(fmt_, const_cast<AVStream *>(st), nullptr);
        if (sar.num <= 0 || sar.den <= 0)
            sar = AVRational{1, 1};
        const char *turn = rotation_ == 90 ? "transpose=dir=clock" : rotation_ == 270 ? "transpose=dir=cclock"
                                                                                       : "hflip,vflip";
        char desc[512];
        std::snprintf(desc, sizeof desc,
                      "buffer@in=video_size=%dx%d:pix_fmt=%d:time_base=1/1000000:pixel_aspect=%d/%d,%s,"
                      "buffersink@out",
                      f->width, f->height, f->format, sar.num, sar.den, turn);
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(rot_graph_, desc, &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        if (ret >= 0)
            ret = avfilter_graph_config(rot_graph_, nullptr);
        if (ret < 0) {
            avfilter_graph_free(&rot_graph_);
            rotation_ = 0;  // cannot turn it: show it as stored rather than nothing
            return f;
        }
        rot_in_ = avfilter_graph_get_filter(rot_graph_, "buffer@in");
        rot_out_ = avfilter_graph_get_filter(rot_graph_, "buffersink@out");
        rot_w_ = f->width;
        rot_h_ = f->height;
        rot_fmt_ = f->format;
    }
    FramePtr in = ref_frame(f);
    in->pts = 0;
    // The graph is built untagged, like the compositor's.
    in->colorspace = AVCOL_SPC_UNSPECIFIED;
    in->color_range = AVCOL_RANGE_UNSPECIFIED;
    if (av_buffersrc_add_frame_flags(rot_in_, in.get(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
        return f;
    FramePtr out = make_frame();
    if (av_buffersink_get_frame(rot_out_, out.get()) < 0)
        return f;
    rotated_ = std::move(out);
    rotated_from_ = f;
    rotated_pts_ = cur_pts_;
    return rotated_.get();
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
            if (hw_pix_fmt_ != AV_PIX_FMT_NONE && out->format == hw_pix_fmt_) {
                if (!hw_sw_)
                    hw_sw_ = make_frame();
                if (!download_hw(out, hw_sw_.get()))
                    throw AvError("download VA-API frame");
                av_frame_unref(out);
                av_frame_ref(out, hw_sw_.get());
            }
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
            if (skip_until_ != INT64_MIN) {
                // Item 9: a picture shown well before the target that no
                // other picture refers to need not be decoded.
                const AVStream *st = fmt_->streams[stream_];
                bool early = false;
                if (pkt_->pts != AV_NOPTS_VALUE) {
                    Micros pp = av_rescale_q(pkt_->pts, st->time_base, AVRational{1, 1000000});
                    if (st->start_time != AV_NOPTS_VALUE)
                        pp -= av_rescale_q(st->start_time, st->time_base, AVRational{1, 1000000});
                    early = pp < skip_until_;
                }
                dec_->skip_frame = early ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
            }
            ret = avcodec_send_packet(dec_, pkt_);
            if (ret < 0 && ret != AVERROR(EAGAIN))
                throw AvError("decode packet", ret);
        }
        av_packet_unref(pkt_);
    }
}

void VideoSource::seek(Micros t, bool backward) {
    ++seeks_;
    // Round 2: keep the time-keyed cache across seeks so scrubbing back
    // over the same region hits RAM.
    // Forward jumps skip non-reference pictures until close to t. A step
    // backwards decodes every picture, so the cache can serve the next steps.
    const char *noskip = std::getenv("LVE_NO_SEEK_SKIP");
    skip_until_ = backward || (noskip && *noskip == '1') ? INT64_MIN : t - std::max<Micros>(2 * frame_dur_, 100000);
    dec_->skip_frame = AVDISCARD_DEFAULT;
    const AVStream *st = fmt_->streams[stream_];
    std::int64_t ts = av_rescale_q(t, AVRational{1, 1000000}, st->time_base);
    if (st->start_time != AV_NOPTS_VALUE)
        ts += st->start_time;
    av_seek_frame(fmt_, stream_, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(dec_);
    eof_ = false;
    decoder_stale_ = false;
    cur_.reset();
    next_.reset();
    cur_pts_ = next_pts_ = INT64_MIN;
}

const AVFrame *VideoSource::decoded_at(Micros t) {
    // Timeline and stream times are both rounded to microseconds; a frame
    // due within a millisecond of t is the one on screen.
    t += 1000;
    // Already showing it.
    if (cur_ && !decoder_stale_ && t >= cur_pts_ && (!next_ || t < next_pts_))
        return cur_.get();
    // Item 8 / round 2: a cached frame at this time, including after a seek.
    if (const AVFrame *f = cached_at(t)) {
        ++cache_hits_;
        return f;
    }
    // Far away, or backwards: seek. Close ahead: decode forward, which is
    // much cheaper than a seek on long-GOP files.
    const Micros ahead_limit = 2 * kSecond;
    const bool backward = cur_ && t < cur_pts_;
    if (backward && (reverse_ || keep_gop_ || cache_budget_ || shared_)) {
        fill_reverse_gop(t);
        if (const AVFrame *f = cached_at(t)) {
            ++cache_hits_;
            return f;
        }
    } else if (decoder_stale_ || !cur_ || t < cur_pts_ || t > cur_pts_ + ahead_limit) {
        seek(t, cur_ && t < cur_pts_ && t >= cur_pts_ - 10 * kSecond);
        decoder_stale_ = false;
    }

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
        remember(cur_, cur_pts_);
        if (cur_pts_ > t)
            break;  // the first frame after a seek is already past t
    }
    if (skip_until_ != INT64_MIN && (!cur_ || cur_pts_ >= skip_until_)) {
        skip_until_ = INT64_MIN;
        dec_->skip_frame = AVDISCARD_DEFAULT;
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
    fifo_off_ = 0;
    positioned_ = false;
}

void AudioSource::fifo_compact() {
    if (!fifo_off_)
        return;
    if (fifo_off_ >= fifo_.size()) {
        fifo_.clear();
        fifo_off_ = 0;
        return;
    }
    if (fifo_off_ > 4096 && fifo_off_ * 2 > fifo_.size()) {
        fifo_.erase(fifo_.begin(), fifo_.begin() + std::ptrdiff_t(fifo_off_));
        fifo_off_ = 0;
    }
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
            const std::size_t old = fifo_.size();
            const bool stereo = frame_->ch_layout.nb_channels == 2;
            // Round 3: skip the resampler when the decoder already matches
            // the mix (48 kHz stereo float).
            if (stereo && frame_->sample_rate == kRate && frame_->format == AV_SAMPLE_FMT_FLT) {
                fifo_.resize(old + std::size_t(frame_->nb_samples) * 2);
                std::memcpy(fifo_.data() + old, frame_->data[0], sizeof(float) * std::size_t(frame_->nb_samples) * 2);
            } else if (stereo && frame_->sample_rate == kRate && frame_->format == AV_SAMPLE_FMT_FLTP) {
                fifo_.resize(old + std::size_t(frame_->nb_samples) * 2);
                const float *l = reinterpret_cast<const float *>(frame_->data[0]);
                const float *r = reinterpret_cast<const float *>(frame_->data[1]);
                float *dst = fifo_.data() + old;
                for (int i = 0; i < frame_->nb_samples; ++i) {
                    dst[2 * i] = l[i];
                    dst[2 * i + 1] = r[i];
                }
            } else {
                const int max_out = swr_get_out_samples(swr_, frame_->nb_samples);
                fifo_.resize(old + std::size_t(max_out) * 2);
                std::uint8_t *dst = reinterpret_cast<std::uint8_t *>(fifo_.data() + old);
                const int got = swr_convert(swr_, &dst, max_out, const_cast<const std::uint8_t **>(frame_->extended_data),
                                            frame_->nb_samples);
                fifo_.resize(old + std::size_t(std::max(got, 0)) * 2);
            }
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

void AudioSource::read(Micros t, int n, float *out) { read_samples(av_rescale(t, kRate, kSecond), n, out); }

void AudioSource::read_samples(std::int64_t want, int n, float *out) {
    const std::int64_t have_end = fifo_start_ + std::int64_t(fifo_avail() / 2);
    if (!positioned_ || want < fifo_start_ || want > have_end + kRate)
        seek(want);
    for (;;) {
        const std::int64_t end = fifo_start_ + std::int64_t(fifo_avail() / 2);
        if (positioned_ && end >= want + n)
            break;
        if (!decode_more())
            break;
    }
    // Drop what is before `want` by advancing the read offset.
    if (positioned_ && want > fifo_start_) {
        const std::size_t drop = std::min(fifo_avail(), std::size_t(want - fifo_start_) * 2);
        fifo_off_ += drop;
        fifo_start_ += std::int64_t(drop / 2);
        fifo_compact();
    }
    std::memset(out, 0, sizeof(float) * std::size_t(n) * 2);
    if (!positioned_)
        return;
    // fifo_start_ can be a little after want right after a seek (pre-roll).
    const std::int64_t lead = std::max<std::int64_t>(0, fifo_start_ - want);
    const std::int64_t avail = std::int64_t(fifo_avail() / 2);
    const std::int64_t count = std::max<std::int64_t>(0, std::min<std::int64_t>(n - lead, avail));
    std::memcpy(out + lead * 2, fifo_.data() + fifo_off_, sizeof(float) * std::size_t(count) * 2);
}

}  // namespace lve

// ---------------------------------------------------------------- probe

namespace lve {

namespace {

std::string codec_label(AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_H264:
        return "H.264";
    case AV_CODEC_ID_HEVC:
        return "H.265";
    case AV_CODEC_ID_AV1:
        return "AV1";
    case AV_CODEC_ID_VP9:
        return "VP9";
    case AV_CODEC_ID_VP8:
        return "VP8";
    case AV_CODEC_ID_MPEG4:
        return "MPEG-4";
    case AV_CODEC_ID_PRORES:
        return "ProRes";
    case AV_CODEC_ID_AAC:
        return "AAC";
    case AV_CODEC_ID_OPUS:
        return "Opus";
    case AV_CODEC_ID_MP3:
        return "MP3";
    case AV_CODEC_ID_FLAC:
        return "FLAC";
    case AV_CODEC_ID_VORBIS:
        return "Vorbis";
    case AV_CODEC_ID_PNG:
        return "PNG";
    case AV_CODEC_ID_MJPEG:
        return "JPEG";
    case AV_CODEC_ID_WEBP:
        return "WebP";
    default:
        break;
    }
    const AVCodecDescriptor *d = avcodec_descriptor_get(id);
    if (!d)
        return "?";
    std::string n = d->name;
    if (n.rfind("pcm_", 0) == 0)
        return "PCM";
    for (auto &ch : n)
        ch = char(std::toupper(static_cast<unsigned char>(ch)));
    return n;
}

bool is_image_codec(AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_PNG:
    case AV_CODEC_ID_MJPEG:
    case AV_CODEC_ID_WEBP:
    case AV_CODEC_ID_BMP:
    case AV_CODEC_ID_TIFF:
    case AV_CODEC_ID_GIF:
    case AV_CODEC_ID_TARGA:
    case AV_CODEC_ID_PPM:
    case AV_CODEC_ID_PGM:
        return true;
    default:
        return false;
    }
}

std::string base_name(const std::string &path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

}  // namespace

bool local_media_path(const std::string &path) {
    if (path.empty())
        return false;
    if (path.find("://") != std::string::npos)
        return false;
    const auto colon = path.find(':');
    if (colon != std::string::npos) {
        const auto slash = path.find('/');
        if (slash == std::string::npos || colon < slash)
            return false;
    }
    return true;
}

int open_media_input(AVFormatContext **fmt, const std::string &path) {
    if (!local_media_path(path))
        return AVERROR(EINVAL);
    AVDictionary *opts = nullptr;
    av_dict_set(&opts, "protocol_whitelist", "file", 0);
    const int ret = avformat_open_input(fmt, path.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    return ret;
}

bool probe_media(const std::string &path, MediaItem &out, std::string *error) {
    AVFormatContext *fmt = nullptr;
    int ret = open_media_input(&fmt, path);
    if (ret < 0) {
        if (error)
            *error = av_error(ret);
        return false;
    }
    ret = avformat_find_stream_info(fmt, nullptr);
    if (ret < 0) {
        avformat_close_input(&fmt);
        if (error)
            *error = av_error(ret);
        return false;
    }
    MediaItem m;
    m.path = path;
    m.name = base_name(path);
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const int as = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    std::string codecs;
    if (vs >= 0) {
        const AVStream *st = fmt->streams[vs];
        const bool cover = st->disposition & AV_DISPOSITION_ATTACHED_PIC;
        const std::string iname = fmt->iformat->name ? fmt->iformat->name : "";
        const bool image = !cover && (iname.find("_pipe") != std::string::npos || iname == "image2" ||
                                      (is_image_codec(st->codecpar->codec_id) && st->nb_frames <= 1 && as < 0));
        if (!cover) {
            m.has_video = true;
            m.width = st->codecpar->width;
            m.height = st->codecpar->height;
            const int rot = stream_rotation(st);
            if (rot == 90 || rot == 270)
                std::swap(m.width, m.height);
            AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
            m.fps = fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 0;
            codecs = codec_label(st->codecpar->codec_id);
            if (image)
                m.type = MediaType::Image;
        }
    }
    if (as >= 0 && m.type != MediaType::Image) {
        m.has_audio = true;
        codecs += (codecs.empty() ? "" : " + ") + codec_label(fmt->streams[as]->codecpar->codec_id);
    }
    m.codecs = codecs;
    if (m.type != MediaType::Image) {
        if (!m.has_video && m.has_audio)
            m.type = MediaType::Audio;
        m.duration = fmt->duration > 0 ? fmt->duration : 0;
        if (m.duration <= 0 && vs >= 0) {
            const AVStream *st = fmt->streams[vs];
            if (st->duration > 0)
                m.duration = av_rescale_q(st->duration, st->time_base, AVRational{1, 1000000});
        }
    }
    avformat_close_input(&fmt);
    if (!m.has_video && !m.has_audio) {
        if (error)
            *error = "no picture or sound in this file";
        return false;
    }
    if (m.type != MediaType::Image && m.duration <= 0) {
        if (error)
            *error = "the file has no length (still being written?)";
        return false;
    }
    out = m;
    return true;
}

FramePtr load_image(const std::string &path, double scale, int tw, int th) {
    AVFormatContext *fmt = nullptr;
    check(open_media_input(&fmt, path), "open image " + path);
    struct Closer {
        AVFormatContext **f;
        ~Closer() { avformat_close_input(f); }
    } closer{&fmt};
    check(avformat_find_stream_info(fmt, nullptr), "probe image");
    const int s = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (s < 0)
        throw AvError("no picture in " + path);
    AVCodecContext *dec = open_decoder(fmt->streams[s], 1);
    struct DecFree {
        AVCodecContext **d;
        ~DecFree() { avcodec_free_context(d); }
    } dfree{&dec};
    AVPacket *pkt = av_packet_alloc();
    FramePtr f = make_frame();
    bool got = false;
    while (!got && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == s && avcodec_send_packet(dec, pkt) >= 0)
            got = avcodec_receive_frame(dec, f.get()) == 0;
        av_packet_unref(pkt);
    }
    if (!got) {
        avcodec_send_packet(dec, nullptr);
        got = avcodec_receive_frame(dec, f.get()) == 0;
    }
    av_packet_free(&pkt);
    if (!got)
        throw AvError("cannot decode image " + path);
    int w = tw > 0 ? tw : std::max(1, int(std::lround(f->width * scale)));
    int h = th > 0 ? th : std::max(1, int(std::lround(f->height * scale)));
    w = std::min(w, 8192);
    h = std::min(h, 8192);
    FramePtr out = make_frame();
    out->width = w;
    out->height = h;
    out->format = AV_PIX_FMT_BGRA;
    check(av_frame_get_buffer(out.get(), 0), "image frame");
    const int flags = (w < f->width ? SWS_AREA : SWS_BICUBIC) | SWS_ACCURATE_RND;
    SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), w, h, AV_PIX_FMT_BGRA, flags,
                                     nullptr, nullptr, nullptr);
    if (!sws)
        throw AvError("cannot convert image " + path);
    sws_scale(sws, f->data, f->linesize, 0, f->height, out->data, out->linesize);
    sws_freeContext(sws);
    // Formats without alpha come out of swscale opaque already.
    return out;
}

bool image_size(const std::string &path, int &w, int &h) {
    AVFormatContext *fmt = nullptr;
    if (open_media_input(&fmt, path) < 0)
        return false;
    bool ok = avformat_find_stream_info(fmt, nullptr) >= 0;
    const int s = ok ? av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) : -1;
    if (s >= 0) {
        w = fmt->streams[s]->codecpar->width;
        h = fmt->streams[s]->codecpar->height;
    }
    avformat_close_input(&fmt);
    return s >= 0 && w > 0 && h > 0;
}

}  // namespace lve
