// SPDX-License-Identifier: GPL-3.0-or-later
#include "conform.hpp"

#include "analyzer.hpp"
#include "writer.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
}

namespace lve {

namespace {

bool interlaced_order(int fo) {
    return fo == AV_FIELD_TT || fo == AV_FIELD_BB || fo == AV_FIELD_TB || fo == AV_FIELD_BT;
}

std::string fps_text(double fps) {
    // Common NTSC rates as exact fractions.
    const struct {
        double v;
        const char *t;
    } known[] = {{24000.0 / 1001, "24000/1001"}, {30000.0 / 1001, "30000/1001"}, {60000.0 / 1001, "60000/1001"}};
    for (const auto &k : known)
        if (std::fabs(fps - k.v) < 1e-3)
            return k.t;
    char b[32];
    std::snprintf(b, sizeof b, "%.6g", fps);
    return b;
}

}  // namespace

ConformPlan conform_plan(const Clip &c, int field_order, double source_fps, double project_fps) {
    ConformPlan p;
    if (c.kind != ClipKind::Media)
        return p;
    const Interpret &in = c.interp;
    std::string f;
    if (in.field == 4) {
        // Inverse telecine: match fields back into film frames, deinterlace
        // any that still comb (orphans at cuts), drop the duplicate in 5.
        f = "fieldmatch=order=auto:combmatch=full,bwdif=mode=send_frame:deint=interlaced,decimate";
        p.ivtc = true;
    } else if (in.field == 2 || in.field == 3 || (in.field == 0 && interlaced_order(field_order))) {
        const char *parity = in.field == 2 ? "tff" : in.field == 3 ? "bff" : "auto";
        f = std::string("bwdif=mode=send_frame:parity=") + parity + ":deint=all";
        p.deinterlace = true;
    }
    // The source frames per second the film needs: the film's rate times
    // the clip's speed (a 2x clip uses twice the source frames).
    double src = source_fps;
    if (p.ivtc)
        src = source_fps * 4.0 / 5.0;
    const double need = project_fps * (c.speed > 0 ? c.speed : 1.0);
    const bool differs = src > 0 && need > 0 && std::fabs(src - need) / need > 0.002 && c.hold == 0;
    if (differs && in.motion == 1) {
        f += std::string(f.empty() ? "" : ",") + "framerate=fps=" + fps_text(need) +
             ":interp_start=0:interp_end=255:scene=100";
        p.out_fps = need;
    } else if (differs && in.motion == 2) {
        p.out_fps = need;
        p.cache_filters = f + std::string(f.empty() ? "" : ",") + "minterpolate=fps=" + fps_text(need) +
                          ":mi_mode=mci:mc_mode=aobmc:me_mode=bidir:vsbmc=1";
        char name[64];
        const std::string key = Analyzer::key_for(c.path) + "|" + p.cache_filters;
        std::snprintf(name, sizeof name, "%016llx.mov",
                      static_cast<unsigned long long>(std::hash<std::string>()(key)));
        p.cache = cache_dir("conform") + "/" + name;
        // Until the cache exists: blend.
        f += std::string(f.empty() ? "" : ",") + "framerate=fps=" + fps_text(need) +
             ":interp_start=0:interp_end=255:scene=100";
    }
    p.filters = f;
    return p;
}

// ------------------------------------------------------------ ConformSource

ConformSource::ConformSource(std::unique_ptr<VideoSource> inner, std::string filters)
    : inner_(std::move(inner)), filters_(std::move(filters)) {
    rate_ = inner_->frame_rate();
    if (rate_.num <= 0)
        rate_ = AVRational{25, 1};
}

ConformSource::~ConformSource() { avfilter_graph_free(&graph_); }

bool ConformSource::build(const AVFrame *f) {
    avfilter_graph_free(&graph_);
    graph_ = avfilter_graph_alloc();
    AVRational sar = inner_->sar();
    if (sar.num <= 0 || sar.den <= 0)
        sar = AVRational{1, 1};
    char head[256];
    std::snprintf(head, sizeof head,
                  "buffer@in=video_size=%dx%d:pix_fmt=%d:time_base=1/1000000:pixel_aspect=%d/%d:frame_rate=%d/%d,",
                  f->width, f->height, f->format, sar.num, sar.den, rate_.num, rate_.den);
    const std::string desc = head + filters_ + ",buffersink@out";
    AVFilterInOut *ins = nullptr, *outs = nullptr;
    int ret = avfilter_graph_parse_ptr(graph_, desc.c_str(), &ins, &outs, nullptr);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    if (ret >= 0)
        ret = avfilter_graph_config(graph_, nullptr);
    if (ret < 0) {
        std::fprintf(stderr, "lunduke-video-editor: conform \"%s\" failed; showing the clip as it is\n",
                     filters_.c_str());
        avfilter_graph_free(&graph_);
        failed_ = true;
        return false;
    }
    in_ = avfilter_graph_get_filter(graph_, "buffer@in");
    out_ = avfilter_graph_get_filter(graph_, "buffersink@out");
    return true;
}

void ConformSource::push(const AVFrame *f, Micros pts) {
    FramePtr in = ref_frame(f);
    in->pts = pts;
    in->colorspace = AVCOL_SPC_UNSPECIFIED;
    in->color_range = AVCOL_RANGE_UNSPECIFIED;
    if (av_buffersrc_add_frame_flags(in_, in.get(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
        failed_ = true;
    fed_ = pts;
    pull();
}

void ConformSource::pull() {
    const AVRational tb = av_buffersink_get_time_base(out_);
    for (;;) {
        FramePtr o = make_frame();
        if (av_buffersink_get_frame(out_, o.get()) < 0)
            break;
        if (o->pts == AV_NOPTS_VALUE)
            continue;
        o->pts = av_rescale_q(o->pts, tb, AVRational{1, 1000000});
        if (!queue_.empty() && o->pts <= queue_.back()->pts)
            continue;
        queue_.push_back(std::move(o));
    }
}

void ConformSource::flush() {
    if (!eof_ && in_) {
        if (av_buffersrc_add_frame_flags(in_, nullptr, 0) < 0)
            failed_ = true;
        pull();
    }
    eof_ = true;
}

void ConformSource::reset(Micros t) {
    queue_.clear();
    eof_ = false;
    // Start a little early: bwdif needs the frame before, fieldmatch and
    // decimate a cycle of five, framerate the frame before.
    const Micros frame = av_rescale_q(1, av_inv_q(rate_), AVRational{1, 1000000});
    const Micros pre = filters_.find("decimate") != std::string::npos ? 12 * frame : 3 * frame;
    const AVFrame *f = inner_->frame_at(std::max<Micros>(0, t - pre));
    if (!f || !build(f))
        return;
    start_ = inner_->pts() + (filters_.find("decimate") != std::string::npos ? 6 * frame : 2 * frame);
    if (start_ > t)
        start_ = std::max<Micros>(0, t);
    if (inner_->pts() <= 0)
        start_ = INT64_MIN;  // from the start of the file nothing is missing
    push(f, inner_->pts());
}

const AVFrame *ConformSource::frame_at(Micros t) {
    if (failed_)
        return inner_->frame_at(t);
    const Micros tq = t + 1000;  // as VideoSource: within a millisecond is on screen
    const bool before_start = start_ != INT64_MIN && tq < start_;
    const bool dropped = start_ != INT64_MIN && !queue_.empty() && tq < queue_.front()->pts;
    if (!graph_ || before_start || dropped || tq > fed_ + 2 * kSecond)
        reset(t);
    if (failed_ || !graph_)
        return inner_->frame_at(t);
    for (;;) {
        while (queue_.size() >= 2 && queue_[1]->pts <= tq)
            queue_.pop_front();
        if (queue_.size() >= 2 && queue_.front()->pts <= tq)
            break;  // the frame on screen, and the next one is known
        if (eof_)
            break;
        const AVFrame *f = inner_->next_frame();
        if (!f) {
            flush();
            continue;
        }
        push(f, inner_->pts());
        if (failed_)
            return inner_->frame_at(t);
    }
    if (queue_.empty())
        return inner_->frame_at(t);
    return queue_.front().get();  // before the first frame: the first one
}

// ------------------------------------------------------------ detection

const char *scan_name(int field) {
    switch (field) {
    case 1: return "progressive";
    case 2: return "interlaced, top field first";
    case 3: return "interlaced, bottom field first";
    case 4: return "telecined (3:2 pulldown)";
    default: return "unknown";
    }
}

ScanInfo detect_scan(const std::string &path, int frames) {
    ScanInfo info;
    std::unique_ptr<VideoSource> src;
    try {
        src = std::make_unique<VideoSource>(path, 0);
    } catch (...) {
        return info;
    }
    info.stored_order = src->field_order();
    const Micros dur = src->duration();
    const AVFrame *f = src->frame_at(dur > 10 * kSecond ? dur / 10 : 0);
    if (!f)
        return info;
    AVFilterGraph *g = avfilter_graph_alloc();
    char desc[256];
    std::snprintf(desc, sizeof desc,
                  "buffer@in=video_size=%dx%d:pix_fmt=%d:time_base=1/1000000:pixel_aspect=1/1,idet,buffersink@out",
                  f->width, f->height, f->format);
    AVFilterInOut *ins = nullptr, *outs = nullptr;
    int ret = avfilter_graph_parse_ptr(g, desc, &ins, &outs, nullptr);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    if (ret >= 0)
        ret = avfilter_graph_config(g, nullptr);
    if (ret < 0) {
        avfilter_graph_free(&g);
        return info;
    }
    AVFilterContext *in = avfilter_graph_get_filter(g, "buffer@in");
    AVFilterContext *out = avfilter_graph_get_filter(g, "buffersink@out");
    auto meta = [](const AVFrame *o, const char *k) {
        const AVDictionaryEntry *e = av_dict_get(o->metadata, k, nullptr, 0);
        return e ? std::atoi(e->value) : 0;
    };
    FramePtr last = make_frame();
    bool have = false;
    for (int i = 0; i < frames && f; ++i) {
        FramePtr fr = ref_frame(f);
        fr->pts = src->pts();
        fr->colorspace = AVCOL_SPC_UNSPECIFIED;
        fr->color_range = AVCOL_RANGE_UNSPECIFIED;
        if (av_buffersrc_add_frame_flags(in, fr.get(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
            break;
        for (;;) {
            FramePtr o = make_frame();
            if (av_buffersink_get_frame(out, o.get()) < 0)
                break;
            ++info.frames;
            // Per-frame single-frame detection gives the repeated-field
            // pattern; the multi-frame totals of the last frame give the rest.
            const AVDictionaryEntry *e = av_dict_get(o->metadata, "lavfi.idet.repeated.current_frame", nullptr, 0);
            if (e && std::strcmp(e->value, "neither") != 0)
                ++info.repeated;
            av_frame_unref(last.get());
            av_frame_move_ref(last.get(), o.get());
            have = true;
        }
        f = src->next_frame();
    }
    if (have) {
        info.progressive = meta(last.get(), "lavfi.idet.multiple.progressive");
        info.tff = meta(last.get(), "lavfi.idet.multiple.tff");
        info.bff = meta(last.get(), "lavfi.idet.multiple.bff");
        info.undetermined = meta(last.get(), "lavfi.idet.multiple.undetermined");
    }
    avfilter_graph_free(&g);
    const int decided = info.progressive + info.tff + info.bff;
    if (decided < 8) {
        // Too little motion to tell: fall back on what the file says.
        info.field = interlaced_order(info.stored_order)
                         ? (info.stored_order == AV_FIELD_BB || info.stored_order == AV_FIELD_BT ? 3 : 2)
                         : info.stored_order == AV_FIELD_PROGRESSIVE ? 1 : 0;
        return info;
    }
    const double inter = double(info.tff + info.bff) / decided;
    const double rep = info.frames ? double(info.repeated) / info.frames : 0;
    // idet's multi-frame vote calls telecined footage interlaced; the
    // pattern of a repeated field in 2 of every 5 frames gives it away.
    if (rep > 0.25 && rep < 0.55 && inter > 0.15)
        info.field = 4;  // 2 of every 5 frames mix two film frames: 3:2 pulldown
    else if (inter > 0.6)
        info.field = info.bff > info.tff ? 3 : 2;
    else
        info.field = 1;
    return info;
}

// ------------------------------------------------------------ optical flow cache

bool render_conform_cache(const std::string &path, const ConformPlan &plan,
                          const std::function<void(double)> &progress, const std::atomic<bool> *stop,
                          std::string *error) {
    if (plan.cache.empty() || plan.cache_filters.empty() || plan.out_fps <= 0) {
        if (error)
            *error = "nothing to render";
        return false;
    }
    const std::string tmp = plan.cache + ".partial.mov";
    try {
        VideoSource src(path, 0);
        const Micros dur = src.duration();
        const AVFrame *f = src.frame_at(0);
        if (!f)
            throw std::runtime_error("no frames");
        AVRational rate = src.frame_rate();
        if (rate.num <= 0)
            rate = AVRational{25, 1};
        AVRational sar = src.sar();
        if (sar.num <= 0 || sar.den <= 0)
            sar = AVRational{1, 1};
        const AVRational out_rate = av_d2q(plan.out_fps, 1001000);
        struct GraphFree {
            void operator()(AVFilterGraph *g) const { avfilter_graph_free(&g); }
        };
        std::unique_ptr<AVFilterGraph, GraphFree> graph(avfilter_graph_alloc());
        AVFilterGraph *g = graph.get();
        char head[256];
        std::snprintf(head, sizeof head,
                      "buffer@in=video_size=%dx%d:pix_fmt=%d:time_base=1/1000000:pixel_aspect=%d/%d:frame_rate=%d/%d,",
                      f->width, f->height, f->format, sar.num, sar.den, rate.num, rate.den);
        const std::string desc = head + plan.cache_filters + ",format=yuv422p10le,buffersink@out";
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(g, desc.c_str(), &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        if (ret >= 0)
            ret = avfilter_graph_config(g, nullptr);
        if (ret < 0)
            throw AvError("conform graph", ret);
        AVFilterContext *in = avfilter_graph_get_filter(g, "buffer@in");
        AVFilterContext *out = avfilter_graph_get_filter(g, "buffersink@out");
        const AVRational tb = av_buffersink_get_time_base(out);
        WriterOptions o;
        o.width = av_buffersink_get_w(out);
        o.height = av_buffersink_get_h(out);
        o.fps = out_rate;
        o.audio = false;
        o.video_codec = "prores_ks";
        o.profile = "standard";
        o.pix_fmt = AV_PIX_FMT_YUV422P10LE;
        o.colour = src.colour();
        o.gop = 1;
        std::unique_ptr<Writer> w = std::make_unique<Writer>(tmp, o);
        bool cancelled = false;
        auto drain = [&] {
            for (;;) {
                FramePtr r = make_frame();
                if (av_buffersink_get_frame(out, r.get()) < 0)
                    break;
                const Micros t = av_rescale_q(r->pts, tb, AVRational{1, 1000000});
                r->pts = av_rescale_q(t, AVRational{1, 1000000}, av_inv_q(out_rate));
                w->video(r.get());
                if (progress && dur > 0)
                    progress(std::min(1.0, double(t) / double(dur)));
            }
        };
        while (f) {
            if (stop && stop->load()) {
                cancelled = true;
                break;
            }
            FramePtr fr = ref_frame(f);
            fr->pts = src.pts();
            fr->colorspace = AVCOL_SPC_UNSPECIFIED;
            fr->color_range = AVCOL_RANGE_UNSPECIFIED;
            if (av_buffersrc_add_frame_flags(in, fr.get(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
                throw std::runtime_error("conform: cannot feed a frame");
            drain();
            f = src.next_frame();
        }
        if (!cancelled) {
            if (av_buffersrc_add_frame_flags(in, nullptr, 0) >= 0)
                drain();
            w->finish();
        }
        w.reset();
        if (cancelled) {
            g_unlink(tmp.c_str());
            if (error)
                *error = "cancelled";
            return false;
        }
        if (g_rename(tmp.c_str(), plan.cache.c_str()) != 0)
            throw std::runtime_error("cannot move the render into the cache");
        return true;
    } catch (const std::exception &e) {
        g_unlink(tmp.c_str());
        if (error)
            *error = e.what();
        return false;
    }
}

}  // namespace lve
