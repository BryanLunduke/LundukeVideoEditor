// SPDX-License-Identifier: GPL-3.0-or-later
#include "conform.hpp"

#include "analyzer.hpp"
#include "writer.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <vector>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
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

ScanInfo detect_scan(const std::string &path, int frames, const std::atomic<bool> *stop) {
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
    for (int i = 0; i < frames && f && !(stop && *stop); ++i) {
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

namespace {

struct GraphFree {
    void operator()(AVFilterGraph *g) const { avfilter_graph_free(&g); }
};

// One stretch of the optical-flow render: output frames [n0, n1) (n1 < 0:
// to the end of the file) into `part`, numbered from 0. Fed from a few
// source frames before n0 so the motion search has its history, as in one
// long render; the frames before n0 are made and dropped.
void render_segment(const std::string &path, const ConformPlan &plan, AVRational out_rate, std::int64_t n0,
                    std::int64_t n1, int threads, const std::string &part, std::atomic<std::int64_t> &done,
                    const std::atomic<bool> *stop, std::atomic<bool> &failed) {
    VideoSource src(path, threads > 1 ? 1 : 0);
    AVRational rate = src.frame_rate();
    if (rate.num <= 0)
        rate = AVRational{25, 1};
    const Micros lead = n0 > 0 ? av_rescale(3, kSecond * rate.den, rate.num) : 0;  // 3 source frames
    const Micros from = std::max<Micros>(0, av_rescale_q(n0, av_inv_q(out_rate), AVRational{1, 1000000}) - lead);
    const AVFrame *f = src.frame_at(from);
    if (!f)
        throw std::runtime_error("no frames");
    AVRational sar = src.sar();
    if (sar.num <= 0 || sar.den <= 0)
        sar = AVRational{1, 1};
    std::unique_ptr<AVFilterGraph, GraphFree> graph(avfilter_graph_alloc());
    AVFilterGraph *g = graph.get();
    if (threads > 1)
        g->nb_threads = 1;  // the stretches are the parallelism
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
    o.threads = threads > 1 ? 1 : 0;
    std::unique_ptr<Writer> w = std::make_unique<Writer>(part, o);
    bool full = false;
    auto drain = [&] {
        for (;;) {
            FramePtr r = make_frame();
            if (av_buffersink_get_frame(out, r.get()) < 0)
                break;
            // minterpolate numbers its frames on the output rate's grid
            // from the first input's time, so n is the same in every stretch.
            const std::int64_t n = av_rescale_q(r->pts, tb, av_inv_q(out_rate));
            if (n < n0)
                continue;
            if (n1 >= 0 && n >= n1) {
                full = true;
                continue;
            }
            r->pts = n - n0;
            w->video(r.get());
            ++done;
        }
    };
    while (f && !full) {
        if ((stop && stop->load()) || failed)
            return;
        FramePtr fr = ref_frame(f);
        fr->pts = src.pts();
        fr->colorspace = AVCOL_SPC_UNSPECIFIED;
        fr->color_range = AVCOL_RANGE_UNSPECIFIED;
        if (av_buffersrc_add_frame_flags(in, fr.get(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
            throw std::runtime_error("conform: cannot feed a frame");
        drain();
        f = src.next_frame();
    }
    if (!full && av_buffersrc_add_frame_flags(in, nullptr, 0) >= 0)
        drain();
    w->finish();
}

// The stretches end to end in one file (stream copy; every frame is a key frame).
void join_parts(const std::vector<std::string> &parts, const std::vector<std::int64_t> &starts, AVRational out_rate,
                const std::string &dst) {
    AVFormatContext *oc = nullptr;
    AVStream *ost = nullptr;
    struct Out {
        AVFormatContext *&oc;
        ~Out() {
            if (oc) {
                if (!(oc->oformat->flags & AVFMT_NOFILE))
                    avio_closep(&oc->pb);
                avformat_free_context(oc);
            }
        }
    } guard{oc};
    struct Pkt {
        AVPacket *p = av_packet_alloc();
        ~Pkt() { av_packet_free(&p); }
        AVPacket *get() const { return p; }
        AVPacket *operator->() const { return p; }
    } pkt;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        AVFormatContext *ic = nullptr;
        int ret = avformat_open_input(&ic, parts[k].c_str(), nullptr, nullptr);
        if (ret < 0)
            throw AvError("conform: open part", ret);
        struct In {
            AVFormatContext *&ic;
            ~In() { avformat_close_input(&ic); }
        } iguard{ic};
        avformat_find_stream_info(ic, nullptr);
        const int vs = av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vs < 0)
            throw std::runtime_error("conform: a part has no picture");
        AVStream *ist = ic->streams[vs];
        if (!oc) {
            ret = avformat_alloc_output_context2(&oc, nullptr, "mov", dst.c_str());
            if (ret < 0)
                throw AvError("conform: output", ret);
            ost = avformat_new_stream(oc, nullptr);
            avcodec_parameters_copy(ost->codecpar, ist->codecpar);
            ost->time_base = av_inv_q(out_rate);
            ost->avg_frame_rate = out_rate;
            ost->r_frame_rate = out_rate;
            av_dict_copy(&ost->metadata, ist->metadata, 0);
            ret = avio_open(&oc->pb, dst.c_str(), AVIO_FLAG_WRITE);
            if (ret < 0)
                throw AvError("conform: output", ret);
            AVDictionary *opts = nullptr;
            av_dict_set(&opts, "movflags", "+faststart", 0);
            ret = avformat_write_header(oc, &opts);
            av_dict_free(&opts);
            if (ret < 0)
                throw AvError("conform: output", ret);
        }
        const std::int64_t off = av_rescale_q(starts[k], av_inv_q(out_rate), ost->time_base);
        while (av_read_frame(ic, pkt.get()) >= 0) {
            if (pkt->stream_index != vs) {
                av_packet_unref(pkt.get());
                continue;
            }
            av_packet_rescale_ts(pkt.get(), ist->time_base, ost->time_base);
            if (pkt->pts != AV_NOPTS_VALUE)
                pkt->pts += off;
            if (pkt->dts != AV_NOPTS_VALUE)
                pkt->dts += off;
            pkt->stream_index = 0;
            pkt->pos = -1;
            ret = av_interleaved_write_frame(oc, pkt.get());
            av_packet_unref(pkt.get());
            if (ret < 0)
                throw AvError("conform: join", ret);
        }
    }
    if (!oc)
        throw std::runtime_error("conform: nothing rendered");
    const int ret = av_write_trailer(oc);
    if (ret < 0)
        throw AvError("conform: join", ret);
}

}  // namespace

int conform_render_threads() {
    const unsigned hw = std::thread::hardware_concurrency();
    return int(std::clamp(hw ? hw : 2u, 1u, 8u));
}

bool render_conform_cache(const std::string &path, const ConformPlan &plan,
                          const std::function<void(double)> &progress, const std::atomic<bool> *stop,
                          std::string *error, int threads) {
    if (plan.cache.empty() || plan.cache_filters.empty() || plan.out_fps <= 0) {
        if (error)
            *error = "nothing to render";
        return false;
    }
    const std::string tmp = plan.cache + ".partial.mov";
    std::vector<std::string> parts;
    auto cleanup = [&] {
        g_unlink(tmp.c_str());
        for (const std::string &p : parts)
            g_unlink(p.c_str());
    };
    try {
        Micros dur;
        {
            VideoSource probe(path, 0);
            dur = probe.duration();
        }
        const AVRational out_rate = av_d2q(plan.out_fps, 1001000);
        const std::int64_t total = std::max<std::int64_t>(1, av_rescale_q(dur, AVRational{1, 1000000}, av_inv_q(out_rate)));
        if (threads <= 0)
            threads = conform_render_threads();
        // Stretches of at least 12 output frames (each spends 3 source
        // frames getting going).
        const int k = int(std::clamp<std::int64_t>(total / 12, 1, threads));
        std::vector<std::int64_t> starts;
        for (int i = 0; i < k; ++i)
            starts.push_back(total * i / k);
        if (k > 1)
            for (int i = 0; i < k; ++i)
                parts.push_back(plan.cache + ".part" + std::to_string(i) + ".mov");
        else
            parts.push_back(tmp);
        std::atomic<std::int64_t> done{0};
        std::atomic<bool> failed{false};
        std::vector<std::string> errors(static_cast<std::size_t>(k));
        std::atomic<int> finished{0};
        auto job = [&](int i) {
            try {
                render_segment(path, plan, out_rate, starts[std::size_t(i)], i + 1 < k ? starts[std::size_t(i) + 1] : -1,
                               k, parts[std::size_t(i)], done, stop, failed);
            } catch (const std::exception &e) {
                errors[std::size_t(i)] = e.what();
                failed = true;
            }
            ++finished;
        };
        std::vector<std::thread> pool;
        for (int i = 0; i < k; ++i)
            pool.emplace_back(job, i);
        while (finished < k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (progress)
                progress(std::min(1.0, double(done) / double(total)));
        }
        for (std::thread &t : pool)
            t.join();
        if (stop && stop->load()) {
            cleanup();
            if (error)
                *error = "cancelled";
            return false;
        }
        for (const std::string &e : errors)
            if (!e.empty())
                throw std::runtime_error(e);
        if (k > 1)
            join_parts(parts, starts, out_rate, tmp);
        if (g_rename(tmp.c_str(), plan.cache.c_str()) != 0)
            throw std::runtime_error("cannot move the render into the cache");
        if (k > 1)
            for (const std::string &p : parts)
                g_unlink(p.c_str());
        if (progress)
            progress(1.0);
        return true;
    } catch (const std::exception &e) {
        cleanup();
        if (error)
            *error = e.what();
        return false;
    }
}

bool conform_proxy_wanted(const ConformPlan &plan) {
    return !plan.filters.empty() || (!plan.cache.empty() && g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS));
}

std::string conform_proxy_file(const std::string &path, const ConformPlan &plan, int width) {
    const bool cached = !plan.cache.empty() && g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS);
    const std::string id = Analyzer::key_for(path) + "|" + plan.filters + "|" + (cached ? plan.cache : std::string()) +
                           "|" + std::to_string(width);
    gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, id.c_str(), -1);
    const std::string key = std::string(sum).substr(0, 24);
    g_free(sum);
    return cache_dir("proxies") + "/conform-" + key + ".mp4";
}

bool render_conform_proxy(const std::string &path, const ConformPlan &plan, int width, const std::string &dst,
                          const std::atomic<bool> *stop, const std::function<void()> &wait, std::string *error,
                          const std::function<void(double)> &progress) {
    const std::string tmp = dst.substr(0, dst.size() - 4) + ".part.mp4";
    SwsContext *sws = nullptr;
    try {
        auto original = std::make_unique<VideoSource>(path, 2);
        const Micros dur = original->duration();
        AVRational rate = plan.out_fps > 0 ? av_d2q(plan.out_fps, 1001000) : original->frame_rate();
        if (rate.num <= 0)
            rate = AVRational{30, 1};
        std::unique_ptr<FrameSource> src;
        if (!plan.cache.empty() && g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS))
            src = std::make_unique<VideoSource>(plan.cache, 2);
        else if (!plan.filters.empty())
            src = std::make_unique<ConformSource>(std::move(original), plan.filters);
        else
            throw std::runtime_error("nothing to conform");
        const int sw = src->width(), sh = src->height();
        const int pw = std::max(2, width & ~1), ph = std::max(2, int(std::lround(double(pw) * sh / std::max(1, sw))) & ~1);
        const ColourTags tags = resolve_colour(src->colour(), sw, sh, src->pix_fmt());
        WriterOptions wo;
        wo.colour = tags;
        wo.width = pw;
        wo.height = ph;
        wo.fps = rate;
        wo.audio = false;
        wo.x264_preset = "ultrafast";
        wo.crf = 22;
        wo.gop = 1;
        wo.threads = 2;
        auto writer = std::make_unique<Writer>(tmp, wo);
        FramePtr pf = make_frame();
        pf->width = pw;
        pf->height = ph;
        pf->format = AV_PIX_FMT_YUV420P;
        check(av_frame_get_buffer(pf.get(), 0), "proxy frame");
        bool cancelled = false;
        for (std::int64_t k = 0;; ++k) {
            const Micros t = av_rescale(k, kSecond * rate.den, rate.num);
            if (t >= dur)
                break;
            if (wait)
                wait();
            if (stop && stop->load()) {
                cancelled = true;
                break;
            }
            const AVFrame *f = src->frame_at(t);
            if (!f)
                break;
            sws = sws_getCachedContext(sws, f->width, f->height, AVPixelFormat(f->format), pw, ph, AV_PIX_FMT_YUV420P,
                                       SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws)
                throw std::runtime_error("proxy scaler");
            const int full = is_full_range(tags) ? 1 : 0;
            const int *co = sws_getCoefficients(SWS_CS_DEFAULT);
            sws_setColorspaceDetails(sws, co, full, co, full, 0, 1 << 16, 1 << 16);
            check(av_frame_make_writable(pf.get()), "proxy writable");
            sws_scale(sws, f->data, f->linesize, 0, f->height, pf->data, pf->linesize);
            pf->pts = k;
            writer->video(pf.get());
            if (progress && dur > 0)
                progress(std::min(1.0, double(t) / double(dur)));
        }
        sws_freeContext(sws);
        sws = nullptr;
        if (cancelled) {
            writer.reset();
            g_unlink(tmp.c_str());
            if (error)
                *error = "cancelled";
            return false;
        }
        writer->finish();
        writer.reset();
        if (g_rename(tmp.c_str(), dst.c_str()) != 0)
            throw std::runtime_error("cannot move the proxy into the cache");
        return true;
    } catch (const std::exception &e) {
        sws_freeContext(sws);
        g_unlink(tmp.c_str());
        if (error)
            *error = e.what();
        return false;
    }
}

}  // namespace lve
