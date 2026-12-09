// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor.hpp"

#include "overlay_render.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

namespace lve {

namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

int even(double v) {
    int i = int(std::lround(v));
    return std::max(2, i & ~1);
}

bool file_exists(const std::string &p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0;
}

constexpr std::size_t kMaxGraphs = 4;

}  // namespace

std::string Compositor::proxy_path(const std::string &path) {
    const auto dot = path.rfind('.');
    const auto slash = path.rfind('/');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return path + ".proxy.mp4";
    return path.substr(0, dot) + ".proxy.mp4";
}

Compositor::Compositor(const Project &project, CompositorOptions options) : project_(project), opt_(options) {
    cw_ = even(project_.width * opt_.scale);
    ch_ = even(project_.height * opt_.scale);
    black_ = make_frame();
    black_->width = cw_;
    black_->height = ch_;
    black_->format = AV_PIX_FMT_YUV420P;
    check(av_frame_get_buffer(black_.get(), 0), "black frame");
    for (int y = 0; y < ch_; ++y)
        std::memset(black_->data[0] + std::ptrdiff_t(y) * black_->linesize[0], 16, std::size_t(cw_));
    for (int p = 1; p < 3; ++p)
        for (int y = 0; y < ch_ / 2; ++y)
            std::memset(black_->data[p] + std::ptrdiff_t(y) * black_->linesize[p], 128, std::size_t(cw_ / 2));
}

Compositor::~Compositor() = default;

VideoSource &Compositor::source(const Clip &clip) {
    auto it = sources_.find(clip.id);
    if (it != sources_.end())
        return *it->second;
    std::string path = clip.path;
    if (opt_.use_proxies) {
        const std::string proxy = proxy_path(clip.path);
        if (file_exists(proxy))
            path = proxy;
    }
    int threads = opt_.decoder_threads;
    if (const char *env = std::getenv("LVE_DECODER_THREADS"))
        threads = std::atoi(env);
    auto src = std::make_unique<VideoSource>(path, threads);
    VideoSource &ref = *src;
    sources_[clip.id] = std::move(src);
    return ref;
}

const AVFrame *Compositor::still(const Clip &clip) {
    auto it = stills_.find(clip.id);
    if (it != stills_.end() && it->second.first == project_.revision())
        return it->second.second.get();
    FramePtr f = clip.kind == ClipKind::Text ? render_text(clip.text, opt_.scale)
                                              : render_image(clip.path, clip.xf.scale * opt_.scale);
    const AVFrame *raw = f.get();
    stills_[clip.id] = {project_.revision(), std::move(f)};
    return raw;
}

std::unique_ptr<Compositor::Graph> Compositor::build(const std::vector<Layer> &layers, const std::string &key) {
    auto g = std::make_unique<Graph>();
    g->key = key;
    g->graph = avfilter_graph_alloc();
    const bool preview_half = opt_.scale < 0.99;
    const char *flags = preview_half ? "bilinear" : "bicubic";
    char sws[64];
    std::snprintf(sws, sizeof sws, "flags=%s", flags);
    g->graph->scale_sws_opts = av_strdup(sws);

    // Collect inputs.
    std::vector<Input> inputs;
    const Clip *base = layers.empty() ? nullptr : layers.front().clip;
    const bool media_base = base && base->kind == ClipKind::Media && base->fit && base->xf.opacity >= 0.999;
    if (!media_base)
        inputs.push_back({0, cw_, ch_, AV_PIX_FMT_YUV420P, {1, 1}});
    for (const auto &l : layers) {
        const Clip &c = *l.clip;
        Input in;
        in.clip = c.id;
        if (c.kind == ClipKind::Media) {
            VideoSource &src = source(c);
            in.w = src.width();
            in.h = src.height();
            in.fmt = src.pix_fmt();
            in.sar = src.sar();
        } else {
            const AVFrame *f = still(c);
            in.w = f->width;
            in.h = f->height;
            in.fmt = AV_PIX_FMT_BGRA;
        }
        inputs.push_back(in);
    }

    // Build the graph text.
    std::string desc;
    char buf[512];
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const Input &in = inputs[i];
        std::snprintf(buf, sizeof buf, "buffer@in%zu=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d[s%zu];",
                      i, in.w, in.h, int(in.fmt), project_.fps_den, project_.fps_num, in.sar.num, in.sar.den, i);
        desc += buf;
    }
    std::string chain;
    std::size_t first_layer = media_base ? 0 : 1;
    // Base picture.
    if (media_base) {
        std::snprintf(buf, sizeof buf, "[s0]scale=%d:%d,setsar=1,format=yuv420p[b0];", cw_, ch_);
    } else {
        std::snprintf(buf, sizeof buf, "[s0]null[b0];");
    }
    desc += buf;
    int b = 0;
    for (std::size_t i = media_base ? 1 : first_layer; i < inputs.size(); ++i) {
        const Clip &c = *project_.clip(inputs[i].clip);
        int w, h, x, y;
        if (c.kind == ClipKind::Media) {
            if (c.fit) {
                w = cw_;
                h = ch_;
                x = y = 0;
            } else {
                w = even(project_.width * c.xf.scale * opt_.scale);
                const double aspect = double(inputs[i].h) / inputs[i].w * inputs[i].sar.den / inputs[i].sar.num;
                h = even(w * aspect);
                x = int(std::lround(c.xf.x * opt_.scale));
                y = int(std::lround(c.xf.y * opt_.scale));
            }
            std::string layer;
            std::snprintf(buf, sizeof buf, "[s%zu]scale=%d:%d,setsar=1", i, w, h);
            layer = buf;
            if (c.xf.opacity < 0.999) {
                std::snprintf(buf, sizeof buf, ",format=yuva420p,lut=a=val*%.4f", std::max(0.0, c.xf.opacity));
                layer += buf;
            }
            std::snprintf(buf, sizeof buf, "[l%zu];", i);
            desc += layer + buf;
        } else {
            x = int(std::lround(c.xf.x * opt_.scale));
            y = int(std::lround(c.xf.y * opt_.scale));
            if (c.xf.opacity < 0.999)
                std::snprintf(buf, sizeof buf, "[s%zu]lutrgb=a=val*%.4f[l%zu];", i, std::max(0.0, c.xf.opacity), i);
            else
                std::snprintf(buf, sizeof buf, "[s%zu]null[l%zu];", i, i);
            desc += buf;
        }
        std::snprintf(buf, sizeof buf, "[b%d][l%zu]overlay=x=%d:y=%d:format=yuv420:eof_action=repeat[b%d];", b, i, x, y,
                      b + 1);
        desc += buf;
        ++b;
    }
    std::snprintf(buf, sizeof buf, "[b%d]format=%s,buffersink@out", b, av_get_pix_fmt_name(opt_.out_format));
    desc += buf;
    g->text = desc;

    AVFilterInOut *ins = nullptr, *outs = nullptr;
    int ret = avfilter_graph_parse_ptr(g->graph, desc.c_str(), &ins, &outs, nullptr);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    check(ret, "parse graph " + desc);
    check(avfilter_graph_config(g->graph, nullptr), "configure graph");

    for (std::size_t i = 0; i < inputs.size(); ++i) {
        std::snprintf(buf, sizeof buf, "buffer@in%zu", i);
        AVFilterContext *ctx = avfilter_graph_get_filter(g->graph, buf);
        if (!ctx)
            throw AvError("lost input " + std::string(buf));
        g->inputs.push_back(ctx);
        g->input_clip.push_back(inputs[i].clip);
    }
    g->sink = avfilter_graph_get_filter(g->graph, "buffersink@out");
    if (!g->sink)
        throw AvError("lost sink");
    ++graphs_built_;
    return g;
}

Compositor::Graph *Compositor::graph_for(Micros t, const std::vector<Layer> &layers) {
    (void)t;
    std::string key = std::to_string(project_.revision());
    for (const auto &l : layers)
        key += "|" + std::to_string(l.clip->id);
    for (auto it = graphs_.begin(); it != graphs_.end(); ++it) {
        if ((*it)->key == key) {
            graphs_.splice(graphs_.begin(), graphs_, it);
            return graphs_.front().get();
        }
    }
    // A new revision makes every cached graph stale.
    graphs_.remove_if([&](const std::unique_ptr<Graph> &g) {
        return g->key.compare(0, g->key.find('|'), std::to_string(project_.revision())) != 0;
    });
    auto t0 = Clock::now();
    graphs_.push_front(build(layers, key));
    times_.build_ms = ms_since(t0);
    while (graphs_.size() > kMaxGraphs)
        graphs_.pop_back();
    return graphs_.front().get();
}

std::string Compositor::describe(Micros t) {
    return graph_for(t, project_.layers_at(t))->text;
}

FramePtr Compositor::render(Micros t) {
    times_ = RenderTimes{};
    const auto layers = project_.layers_at(t);
    Graph *g = graph_for(t, layers);

    auto t0 = Clock::now();
    std::vector<const AVFrame *> frames(g->inputs.size(), nullptr);
    for (std::size_t i = 0; i < g->inputs.size(); ++i) {
        const int id = g->input_clip[i];
        if (id == 0) {
            frames[i] = black_.get();
            continue;
        }
        const Clip &c = *project_.clip(id);
        frames[i] = c.kind == ClipKind::Media ? source(c).frame_at(c.source_time(t)) : still(c);
        if (!frames[i])
            frames[i] = black_.get();  // unreadable file: never stall the graph
    }
    times_.decode_ms = ms_since(t0);

    t0 = Clock::now();
    const std::int64_t pts = g->pts++;
    for (std::size_t i = 0; i < g->inputs.size(); ++i) {
        FramePtr f = ref_frame(frames[i]);
        // A black stand-in for a broken source does not match the input size.
        if (frames[i] == black_.get() && g->input_clip[i] != 0)
            throw AvError("source frame missing for clip " + std::to_string(g->input_clip[i]));
        f->pts = pts;
        f->pict_type = AV_PICTURE_TYPE_NONE;
        check(av_buffersrc_add_frame_flags(g->inputs[i], f.get(), 0), "push frame");
    }
    FramePtr out = make_frame();
    int ret = av_buffersink_get_frame(g->sink, out.get());
    if (ret == AVERROR(EAGAIN)) {
        // The overlay waits for one more frame on some FFmpeg builds. Feed a
        // repeat and take the first output.
        for (std::size_t i = 0; i < g->inputs.size(); ++i) {
            FramePtr f = ref_frame(frames[i]);
            f->pts = g->pts;
            check(av_buffersrc_add_frame_flags(g->inputs[i], f.get(), 0), "push frame");
        }
        ++g->pts;
        ret = av_buffersink_get_frame(g->sink, out.get());
    }
    check(ret, "pull frame");
    // Drain anything extra so the next call starts clean.
    for (FramePtr extra = make_frame(); av_buffersink_get_frame(g->sink, extra.get()) >= 0; av_frame_unref(extra.get())) {
    }
    times_.graph_ms = ms_since(t0);
    out->pts = t;
    evict(t);
    return out;
}

void Compositor::evict(Micros t) {
    for (auto it = sources_.begin(); it != sources_.end();) {
        const Clip *c = project_.clip(it->first);
        const bool near = c && c->start - opt_.keep_window <= t && t <= c->end() + opt_.keep_window;
        if (near) {
            ++it;
            continue;
        }
        // A cached graph for another segment may still name this clip; its
        // input is refilled from a fresh decoder if that segment comes back.
        it = sources_.erase(it);
    }
    for (auto it = stills_.begin(); it != stills_.end();) {
        const Clip *c = project_.clip(it->first);
        if (c && c->start - opt_.keep_window <= t && t <= c->end() + opt_.keep_window)
            ++it;
        else
            it = stills_.erase(it);
    }
}

}  // namespace lve
