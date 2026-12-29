// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor.hpp"
#include "nested.hpp"

#include <cstdlib>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "conform.hpp"

#include "grade.hpp"
#include "overlay_render.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <map>
#include <mutex>
#include <thread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <functional>
#include <vector>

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

constexpr std::size_t kMaxGraphs = 16;

void rotated_box(int w, int h, double deg, int &rw, int &rh) {
    const double a = deg * M_PI / 180.0;
    rw = even(std::fabs(w * std::cos(a)) + std::fabs(h * std::sin(a)));
    rh = even(std::fabs(w * std::sin(a)) + std::fabs(h * std::cos(a)));
}

bool rotated(const Clip &c) { return std::fabs(std::fmod(c.xf.rotation, 360.0)) > 0.01; }

// A cache key for the wipe edge (1/4096 steps), or -1 for no wipe (all shown).
int wipe_edge(double wipe) {
    if (wipe >= 1.0)
        return -1;
    return int(std::lround(std::clamp(wipe, 0.0, 1.0) * 4096));
}

// One row of a wipe mask: `a` left of a soft edge at `wipe` (0..1), 0 right of it.
void wipe_row(std::vector<std::uint8_t> &row, int w, int a, double wipe) {
    row.assign(std::size_t(std::max(1, w)), std::uint8_t(a));
    if (wipe >= 1.0)
        return;
    const double feather = std::max(2.0, w * 0.03);
    const double edge = std::clamp(wipe, 0.0, 1.0) * (w + feather) - feather * 0.5;
    for (int x = 0; x < w; ++x) {
        const double cov = std::clamp((edge - (x + 0.5)) / feather + 0.5, 0.0, 1.0);
        row[std::size_t(x)] = std::uint8_t(std::lround(a * cov));
    }
}

bool is_dip(TransitionType t) { return t == TransitionType::DipBlack || t == TransitionType::DipWhite; }

}  // namespace

bool Compositor::mixed_gpu_safe(const std::vector<Layer> &layers) const {
    for (const auto &l : layers) {
        if (!l.clip)
            continue;
        const Clip &c = *l.clip;
        // Mixed GPU only composites two Media/Image layers. Titles, captions
        // and other picture kinds have to stay on the graph so they match export.
        if (c.kind != ClipKind::Media && c.kind != ClipKind::Image && c.kind != ClipKind::Adjust)
            return false;
        if (clip_chroma(c) || clip_crop(c).any() || clip_blurfill(c) || rotated(c) || c.moves())
            return false;
        for (const auto &e : c.effects) {
            if (!e.enabled || e.type == "chroma" || e.type == "fade" || e.type == "crop")
                continue;
            if (e.type == "crt") {
                // Mixed GPU only applies scanlines. Curve and glow are 0..100
                // and stay on the graph, so any non-zero value leaves this path.
                if (effect_value(e, "curve") > 0.0 || effect_value(e, "glow") > 0.0)
                    return false;
                continue;
            }
            if (!video_filter(e, opt_.scale, cw_, ch_, &c, opt_.preview).empty())
                return false;
        }
    }
    return true;
}

Placement place_picture(const Project &p, const Clip &c, int sw, int sh, AVRational sar, double scale, bool media) {
    Placement pl;
    const int cw = even(p.width * scale), ch = even(p.height * scale);
    const double sa = sar.num > 0 && sar.den > 0 ? double(sar.num) / sar.den : 1.0;
    const double da = std::max(1e-3, double(sw) * sa / std::max(1, sh));
    if (c.fit) {
        int w = cw, h = even(cw / da);
        if (c.fill ? h < ch : h > ch) {
            h = ch;
            w = even(ch * da);
        }
        pl.w = w;
        pl.h = h;
        pl.x = (cw - w) / 2;
        pl.y = (ch - h) / 2;
        return pl;
    }
    if (media) {
        pl.w = even(p.width * c.xf.scale * scale);
        pl.h = even(pl.w / da);
    } else {
        pl.w = std::max(2, int(std::lround(sw * c.xf.scale * scale)));
        pl.h = std::max(2, int(std::lround(sh * c.xf.scale * scale)));
    }
    pl.x = int(std::lround(c.xf.x * scale));
    pl.y = int(std::lround(c.xf.y * scale));
    return pl;
}

FramePtr solid_frame(int w, int h, AVPixelFormat fmt, std::uint32_t rgb) {
    // BT.709 limited range, the working space.
    const double r = ((rgb >> 16) & 255) / 255.0, g = ((rgb >> 8) & 255) / 255.0, b = (rgb & 255) / 255.0;
    const double yy = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    const double Y = 16 + 219 * yy, U = 128 + 224 * (b - yy) / 1.8556, V = 128 + 224 * (r - yy) / 1.5748;
    FramePtr f = make_frame();
    f->width = w;
    f->height = h;
    f->format = fmt;
    check(av_frame_get_buffer(f.get(), 0), "solid frame");
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(fmt);
    const int depth = d->comp[0].depth;
    const double k = depth > 8 ? double(1 << (depth - 8)) : 1.0;
    const double vals[4] = {Y * k, U * k, V * k, double((1 << depth) - 1)};
    const int planes = av_pix_fmt_count_planes(fmt);
    for (int pl = 0; pl < planes; ++pl) {
        const int pw = (pl == 1 || pl == 2) ? AV_CEIL_RSHIFT(w, d->log2_chroma_w) : w;
        const int ph = (pl == 1 || pl == 2) ? AV_CEIL_RSHIFT(h, d->log2_chroma_h) : h;
        const unsigned v = unsigned(std::lround(vals[pl]));
        for (int y = 0; y < ph; ++y) {
            std::uint8_t *row = f->data[pl] + std::ptrdiff_t(y) * f->linesize[pl];
            if (depth > 8) {
                auto *r16 = reinterpret_cast<std::uint16_t *>(row);
                for (int x = 0; x < pw; ++x)
                    r16[x] = std::uint16_t(v);
            } else {
                std::memset(row, int(v), std::size_t(pw));
            }
        }
    }
    return f;
}

void Compositor::LayerPool::start(int n) {
    n = std::clamp(n, 2, 4);
    for (int i = 0; i < n; ++i)
        threads.emplace_back([this] {
            int seen = 0;
            for (;;) {
                std::function<void()> fn;
                {
                    std::unique_lock<std::mutex> lock(mu);
                    cv.wait(lock, [&] { return quit || gen != seen; });
                    if (quit)
                        return;
                    seen = gen;
                    fn = job;
                }
                if (fn)
                    fn();
                {
                    std::lock_guard<std::mutex> lock(mu);
                    ++done;
                }
                cv.notify_all();
            }
        });
}

void Compositor::LayerPool::stop() {
    {
        std::lock_guard<std::mutex> lock(mu);
        quit = true;
    }
    cv.notify_all();
    for (auto &t : threads)
        if (t.joinable())
            t.join();
    threads.clear();
}

void Compositor::LayerPool::run_n(int n, const std::function<void(int)> &fn) {
    if (n <= 0)
        return;
    if (threads.empty() || n == 1) {
        for (int i = 0; i < n; ++i)
            fn(i);
        return;
    }
    std::atomic<int> next{0};
    {
        std::lock_guard<std::mutex> lock(mu);
        pending = int(threads.size());
        done = 0;
        job = [&] {
            for (;;) {
                const int i = next.fetch_add(1);
                if (i >= n)
                    return;
                fn(i);
            }
        };
        ++gen;
    }
    cv.notify_all();
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&] { return done >= pending; });
    job = nullptr;
}

Compositor::Compositor(const Project &project, CompositorOptions options) : project_(project), opt_(std::move(options)) {
    cw_ = even(project_.width * opt_.scale);
    ch_ = even(project_.height * opt_.scale);
    work_ = working_format(opt_.depth, opt_.chroma);
    work_alpha_ = working_alpha_format(opt_.depth, opt_.chroma);
    black_ = solid_frame(cw_, ch_, work_, 0x000000);
    pool_.start(3);
}

Compositor::~Compositor() {
    stop_preroll();
    pool_.stop();
    graphs_.clear();
    sws_freeContext(conform_sws_);
    sws_freeContext(fast_sws_);
    sws_freeContext(place_sws_);
    sws_freeContext(place_scale_sws_);
}

AVPixelFormat Compositor::alpha_fmt() const { return opt_.depth > 8 ? AV_PIX_FMT_GRAY10LE : AV_PIX_FMT_GRAY8; }

std::string Compositor::alpha_join(const std::string &pic, const std::string &alpha, const std::string &out,
                                   const std::string &si) const {
    if (opt_.depth <= 8)
        return pic + alpha + "alphamerge" + out + ";";
    // alphamerge is 8-bit only; mergeplanes keeps 10 bits: Y U V from the
    // picture, A from the gray plane.
    return pic + "format=" + av_get_pix_fmt_name(work_) + "[mf" + si + "];[mf" + si + "]" + alpha +
           "mergeplanes=map0s=0:map0p=0:map1s=0:map1p=1:map2s=0:map2p=2:map3s=1:map3p=0:format=" +
           av_get_pix_fmt_name(work_alpha_) + out + ";";
}

ColourTags Compositor::layer_colour(const Clip &c, FrameSource &src) const {
    return interpret_colour(resolve_colour(src.colour(), src.width(), src.height(), src.pix_fmt()), c.interp.space,
                            c.interp.range);
}

namespace {

// Scan type and frame rate per file (path, size and modification time), for
// the whole process: every compositor (preview, before/after, export) shares
// it, so a file is probed once.
std::mutex probe_mutex;
std::map<std::string, std::pair<int, double>> probe_cache;

std::string probe_key(const std::string &path) {
    GStatBuf st;
    if (path.empty() || g_stat(path.c_str(), &st) != 0)
        return {};
    return path + "|" + std::to_string(std::int64_t(st.st_size)) + "|" + std::to_string(std::int64_t(st.st_mtime));
}

bool lookup_probe(const std::string &key, int &field_order, double &fps) {
    if (key.empty())
        return false;
    std::lock_guard<std::mutex> lock(probe_mutex);
    auto it = probe_cache.find(key);
    if (it == probe_cache.end())
        return false;
    field_order = it->second.first;
    fps = it->second.second;
    return true;
}

void store_probe(const std::string &key, int field_order, double fps) {
    if (key.empty())
        return;
    std::lock_guard<std::mutex> lock(probe_mutex);
    if (probe_cache.size() > 4096)
        probe_cache.clear();
    probe_cache[key] = {field_order, fps};
}

}  // namespace

FrameSource &Compositor::source(const Clip &clip) {
    // FW8: a nested sequence renders itself.
    if (const int seq = sequence_of(clip.path)) {
        // Kept while what the sequence shows is the same (see nested_signature).
        const std::string key = clip.path + "|" + nested_sigs_.get(project_, seq);
        auto it = sources_.find(clip.id);
        if (it != sources_.end() && source_paths_[clip.id] == key)
            return *it->second;
        // nest_sequence refuses cycles; NestedSource still guards a corrupt
        // in-memory project so a cycle cannot hang or stack-overflow.
        auto src = std::make_unique<NestedSource>(project_, seq, opt_);
        FrameSource &ref = *src;
        sources_[clip.id] = std::move(src);
        source_paths_[clip.id] = key;
        plans_.erase(clip.id);
        return ref;
    }
    // FW11: what the clip's frames need (deinterlace, inverse telecine,
    // frame blending, an optical-flow render). Part of the key, so a change
    // of settings opens the source again.
    auto plan_key = [&](const ConformPlan &pl) { return clip.path + "|" + pl.filters + "|" + pl.cache; };
    auto it = sources_.find(clip.id);
    if (it != sources_.end()) {
        auto pi = plans_.find(clip.id);
        if (pi != plans_.end() && conform_plan(clip, pi->second.field_order, pi->second.fps, project_.fps()).filters ==
                                      pi->second.plan.filters &&
            source_paths_[clip.id] == plan_key(pi->second.plan) &&
            (pi->second.plan.cache.empty() || pi->second.cache_used == bool(g_file_test(pi->second.plan.cache.c_str(), G_FILE_TEST_EXISTS))))
            return *it->second;
        sources_.erase(it);  // relinked to another file, or new conform settings
    }
    // P4: a source the preroll thread opened ahead of this cut.
    if (take_prepared(clip))
        return *sources_[clip.id];
    Opened o = open_source(clip, project_.fps(), opener());
    FrameSource &ref = *o.src;
    install(clip.id, std::move(o));
    return ref;
}

void Compositor::install(int id, Opened &&o) {
    sources_[id] = std::move(o.src);
    source_paths_[id] = o.key;
    if (o.has_plan)
        plans_[id] = o.info;
    else
        plans_.erase(id);
}

Compositor::Opener Compositor::opener() const {
    Opener op;
    op.proxy_for = opt_.proxy_for;
    op.conform_proxy_for = opt_.conform_proxy_for;
    op.threads = opt_.decoder_threads;
    op.cache_bytes = std::size_t(std::max(0, opt_.frame_cache_mb)) << 20;
    op.shared = opt_.shared_cache;
    op.cache_w = cw_;
    op.cache_h = ch_;
    if (const char *env = std::getenv("LVE_FRAME_CACHE_MB"))
        op.cache_bytes = std::size_t(std::max(0, std::atoi(env))) << 20;
    if (const char *env = std::getenv("LVE_DECODER_THREADS"))
        op.threads = std::atoi(env);
    op.draft = opt_.draft_decode;
    op.slice = opt_.slice_threads;
    if (const char *env = std::getenv("LVE_DRAFT_DECODE"); env && *env)
        op.draft = op.draft && *env != '0';
    return op;
}

// Open a media clip's frames: its conformed proxy or cache, a conform of the
// original, its proxy, or the original. Touches no compositor state, so the
// preroll thread can run it (P4).
Compositor::Opened Compositor::open_source(const Clip &clip, double project_fps, const Opener &op) {
    const int threads = op.threads;
    auto plan_key = [&](const ConformPlan &pl) { return clip.path + "|" + pl.filters + "|" + pl.cache; };
    Opened out;
    // The original's scan type and rate decide the plan (a proxy is
    // progressive and may be at another size). They come from a probe cache
    // when this file was opened before: opening and probing the full-size
    // original on every seek and cut, only to then read the proxy, was most
    // of a proxy seek (review-1 P3).
    std::unique_ptr<VideoSource> original;
    auto open_original = [&] {
        if (!original)
            original = std::make_unique<VideoSource>(clip.path, threads, op.slice);
    };
    int field_order = 0;
    double fps = 0;
    const std::string pkey = probe_key(clip.path);
    if (!lookup_probe(pkey, field_order, fps)) try {
        open_original();
        field_order = original->field_order();
        const AVRational fr = original->frame_rate();
        fps = fr.num > 0 ? av_q2d(fr) : 0;
        store_probe(pkey, field_order, fps);
    } catch (const std::exception &) {
        // The original is offline: a proxy still plays, as it is.
        const std::string proxy = op.proxy_for ? op.proxy_for(clip.path) : std::string();
        if (proxy.empty())
            throw;
        auto v = std::make_unique<VideoSource>(proxy, threads, op.slice);
        {
            if (op.shared) {
                v->set_shared_cache(&SharedFrameCache::preview());
                v->set_cache_preview_size(op.cache_w, op.cache_h);
            } else {
                v->set_frame_cache_bytes(op.cache_bytes);
            }
            v->set_draft(op.draft);
            v->set_keep_gop(op.shared || op.cache_bytes > 0);
            v->set_reverse(op.shared);
        }
        out.src = std::move(v);
        out.key = clip.path + "|offline";
        return out;
    }
    const ConformPlan plan = conform_plan(clip, field_order, fps, project_fps);
    PlanInfo info{plan, field_order, fps, false};
    std::unique_ptr<FrameSource> src;
    // Fix 6: a conformed clip's own proxy (made from the conformed frames).
    if (op.conform_proxy_for && conform_proxy_wanted(plan)) {
        const std::string px = op.conform_proxy_for(clip.path, plan);
        if (!px.empty()) {
            try {
                src = std::make_unique<VideoSource>(px, threads, op.slice);
                info.cache_used = !plan.cache.empty() && g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS);
            } catch (const std::exception &) {
            }
        }
    }
    if (!src && !plan.cache.empty() && g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS)) {
        try {
            src = std::make_unique<VideoSource>(plan.cache, threads, op.slice);
            info.cache_used = true;
        } catch (const std::exception &) {
        }
    }
    if (!src && !plan.filters.empty()) {
        // Conformed clips read the original: a proxy has lost the fields.
        open_original();
        src = std::make_unique<ConformSource>(std::move(original), plan.filters);
    }
    if (!src) {
        std::string path = clip.path;
        if (op.proxy_for) {
            const std::string proxy = op.proxy_for(clip.path);
            if (!proxy.empty())
                path = proxy;
        }
        if (path == clip.path) {
            open_original();
            src = std::move(original);
        } else {
            try {
                src = std::make_unique<VideoSource>(path, threads, op.slice);
            } catch (const std::exception &) {
                open_original();
                src = std::move(original);  // broken proxy: use the original
            }
        }
    }
    if (auto *v = dynamic_cast<VideoSource *>(src.get())) {
        if (op.shared) {
            v->set_shared_cache(&SharedFrameCache::preview());
            v->set_cache_preview_size(op.cache_w, op.cache_h);
        } else {
            v->set_frame_cache_bytes(op.cache_bytes);
        }
        v->set_draft(op.draft);
        v->set_keep_gop(op.shared || op.cache_bytes > 0);
        v->set_reverse(op.shared);
    }
    out.src = std::move(src);
    out.key = plan_key(plan);
    out.has_plan = true;
    out.info = info;
    return out;
}

// ---------------------------------------------------------------- preroll (P4)

// Open the next clip's source on a helper thread about a second before the
// cut, and decode its first frame, so the render thread doesn't stall on
// the open and the seek into a long-GOP original when the cut arrives.
void Compositor::preroll(Micros t, Micros ahead) {
    const Clip *next = nullptr;
    {
        std::lock_guard<std::mutex> lock(prep_mutex_);
        for (const auto &tr : project_.tracks) {
            if (!tr.picture() || tr.hidden)
                continue;
            for (const auto &c : tr.clips) {
                if (reverse_) {
                    if (c.end() >= t || c.end() < t - ahead)
                        continue;
                } else if (c.start <= t || c.start > t + ahead) {
                    continue;
                }
                if (c.kind != ClipKind::Media || c.path.empty() || sequence_of(c.path) || offline_clips_.count(c.id))
                    continue;
                if (!next)
                    next = &c;
                else if (reverse_ ? c.end() > next->end() : c.start < next->start)
                    next = &c;
            }
        }
        // Each prepared source holds a decoder (frame threads and buffers, tens
        // of MB at 1080p), so never more than a couple ahead of the playhead,
        // however dense the cuts are (review-1 P4, memory follow-up).
        if (next && !prep_job_ && prepared_.size() < max_prepared() && !sources_.count(next->id) &&
            !prepared_.count(next->id)) {
            prep_job_ = std::make_unique<PrepJob>(PrepJob{*next, project_.fps(), opener()});
            if (!prep_thread_.joinable())
                prep_thread_ = std::thread([this] { prep_run(); });
            prep_cv_.notify_all();
        }
    }
    if (!next)
        return;
    // Warm the upcoming segment's filter graph on this (render) thread so
    // the first frame after the cut does not stall in avfilter_graph_config.
    const Micros at = reverse_ ? std::max<Micros>(0, next->end() - project_.frame_time(1)) : next->start;
    try {
        now_ = at;
        const auto layers = usable(with_views(project_.layers_at(at)));
        gpu_grade_frame(layers, at);
        if (!layers.empty())
            graph_for(layers);
    } catch (const std::exception &) {
    }
}

bool Compositor::graph_cached_for(Micros t) {
    now_ = t;
    const auto layers = usable(with_views(project_.layers_at(t)));
    gpu_grade_frame(layers, t);
    std::string key = skip_grade_ ? "Lsg1" : "Lsg0";
    for (const auto &l : layers)
        key += "|" + std::to_string(l.clip->id) + (l.outgoing ? "o" : "");
    for (const auto &g : graphs_)
        if (g->key == key)
            return true;
    return false;
}

void Compositor::prep_run() {
    std::unique_lock<std::mutex> lock(prep_mutex_);
    for (;;) {
        prep_cv_.wait(lock, [&] { return prep_quit_ || prep_job_; });
        if (prep_quit_)
            return;
        const PrepJob job = *prep_job_;
        lock.unlock();
        Opened o;
        try {
            o = open_source(job.clip, job.fps, job.op);
            o.src->frame_at(job.clip.source_time(reverse_ ? std::max(job.clip.start, job.clip.end() - 1) : job.clip.start));
        } catch (const std::exception &) {
            o.src.reset();  // the render thread opens it (and reports why) itself
        }
        lock.lock();
        if (o.src) {
            Prepared pr;
            pr.path = job.clip.path;
            pr.opened = std::move(o);
            prepared_[job.clip.id] = std::move(pr);
        }
        prep_job_.reset();
        lock.unlock();
#ifdef __GLIBC__
        // Opening a decoder allocates and frees many large buffers; give the
        // free ones back from this helper thread (never the render thread),
        // so playback with preroll does not ratchet the resident size up.
        malloc_trim(0);
#endif
        lock.lock();
    }
}

bool Compositor::take_prepared(const Clip &clip) {
    Opened o;
    {
        std::lock_guard<std::mutex> lock(prep_mutex_);
        auto it = prepared_.find(clip.id);
        if (it == prepared_.end())
            return false;
        Prepared pr = std::move(it->second);
        prepared_.erase(it);
        if (pr.path != clip.path)
            return false;
        o = std::move(pr.opened);
    }
    // Still what source() would open now (conform settings unchanged)?
    if (o.has_plan) {
        const ConformPlan plan = conform_plan(clip, o.info.field_order, o.info.fps, project_.fps());
        if (plan.filters != o.info.plan.filters || plan.cache != o.info.plan.cache)
            return false;
    }
    install(clip.id, std::move(o));
    return true;
}

void Compositor::stop_preroll() {
    {
        std::lock_guard<std::mutex> lock(prep_mutex_);
        prep_quit_ = true;
    }
    prep_cv_.notify_all();
    if (prep_thread_.joinable())
        prep_thread_.join();
}


const AVFrame *Compositor::still(const Clip &clip) {
    std::string key;
    char buf[128];
    int tw = 0, th = 0;
    if (clip.kind == ClipKind::Text) {
        const TextStyle s = framed_text(clip.text, project_.width);
        std::snprintf(buf, sizeof buf, "T|%.4f|%.3f|%d%d%d|%08x%08x%.2f%d%d%08x%08x%d|", opt_.scale * clip.xf.scale,
                      s.size, s.bold, s.italic, s.align, s.color, s.outline, s.outline_width, s.shadow, s.box,
                      s.box_color, s.accent, s.padding);
        key = buf + s.font + "|" + std::to_string(s.even_lines) + std::to_string(s.wrap) + "|" + s.text;
    } else {
        auto it = image_sizes_.find(clip.path);
        if (it == image_sizes_.end()) {
            int iw = 0, ih = 0;
            if (!image_size(clip.path, iw, ih))
                throw AvError("cannot read image " + clip.path);
            it = image_sizes_.emplace(clip.path, std::make_pair(iw, ih)).first;
        }
        const Placement pl = place_picture(project_, clip, it->second.first, it->second.second, AVRational{1, 1},
                                           opt_.scale, false);
        tw = pl.w;
        th = pl.h;
        std::snprintf(buf, sizeof buf, "I|%dx%d|", tw, th);
        key = buf + clip.path;
    }
    auto it = stills_.find(clip.id);
    if (it != stills_.end() && it->second.first == key)
        return it->second.second.get();
    FramePtr f = clip.kind == ClipKind::Text
                     ? render_text(framed_text(clip.text, project_.width), opt_.scale * clip.xf.scale)
                     : load_image(clip.path, 1.0, tw, th);
    const AVFrame *raw = f.get();
    stills_[clip.id] = {key, std::move(f)};
    return raw;
}

std::vector<Layer> Compositor::usable(const std::vector<Layer> &layers) {
    std::vector<Layer> out;
    for (const auto &l : layers) {
        const Clip &c = *l.clip;
        if (auto off = offline_clips_.find(c.id); off != offline_clips_.end()) {
            if (off->second == c.path)
                continue;
            offline_clips_.erase(off);
        }
        try {
            if (c.kind == ClipKind::Adjust) {
                // No picture of its own; nothing to grade under nothing.
                if (!opt_.effects || c.grade.identity())
                    continue;
            } else if (c.kind == ClipKind::Media) {
                source(c);
            } else {
                still(c);
            }
            out.push_back(l);
        } catch (const std::exception &e) {
            offline_clips_[c.id] = c.path;
            if (!c.path.empty() && offline_paths_.insert(c.path).second)
                std::fprintf(stderr, "lunduke-video-editor: media offline: %s (%s)\n", c.path.c_str(), e.what());
        }
    }
    return out;
}

FramePtr Compositor::conform(const AVFrame *f, int w, int h, AVPixelFormat fmt) {
    FramePtr out = make_frame();
    out->width = w;
    out->height = h;
    out->format = fmt;
    check(av_frame_get_buffer(out.get(), 0), "conform frame");
    conform_sws_ = sws_getCachedContext(conform_sws_, f->width, f->height, AVPixelFormat(f->format), w, h, fmt,
                                        SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (conform_sws_)
        sws_scale(conform_sws_, f->data, f->linesize, 0, f->height, out->data, out->linesize);
    return out;
}

FramePtr Compositor::try_fast(const std::vector<Layer> &layers, Micros t) {
    if (const char *off = std::getenv("LVE_NO_FAST_COMPOSITE"); off && *off == '1')
        return {};
    if (opt_.depth != 8 || opt_.chroma != 420 || (!opt_.gpu_grade && !opt_.ram_grade && !opt_.output_lut.empty()))
        return {};
    // The graph always lands in the 8-bit working format first. A 10-bit
    // output with an 8-bit working space must still flatten (test_10bit).
    if (opt_.out_format != work_ && opt_.out_format != AV_PIX_FMT_RGBA && opt_.out_format != AV_PIX_FMT_NV12)
        return {};
    const Clip *title = nullptr;
    const Clip *media = nullptr;
    if (layers.size() == 1) {
        media = layers.front().clip;
    } else if (layers.size() == 2 && layers[1].clip->kind == ClipKind::Text && layers[0].clip->kind == ClipKind::Media &&
               opt_.out_format == AV_PIX_FMT_RGBA) {
        // Static title over a straight cut: stamp the cached raster, no graph.
        media = layers[0].clip;
        title = layers[1].clip;
        if (title->moves())
            return {};
        const LayerState ts = project_.layer_state(layers[1], t);
        if (ts.alpha < 0.999 || std::fabs(ts.dx) > 0.5 || std::fabs(ts.dy) > 0.5)
            return {};
    } else {
        return {};
    }
    const Clip &c = *media;
    if (c.kind != ClipKind::Media || !c.fit || rotated(c) || c.moves() || layers.front().outgoing)
        return {};
    auto fade_on = [&] {
        const Effect *f = c.effect("fade");
        if (!f)
            return false;
        auto pv = [&](const char *k, double d) {
            auto it = f->params.find(k);
            return it == f->params.end() ? d : it->second;
        };
        return pv("in", 1.0) > 0 || pv("out", 1.0) > 0;
    };
    const bool const_opacity = c.xf.opacity < 0.999 && !c.has_keys("opacity") && c.transition == 0 && !fade_on();
    if ((project_.needs_alpha(c) && !const_opacity) || c.transition > 0)
        return {};
    if (opt_.effects) {
        if (clip_crop(c).any() || clip_chroma(c) || clip_blurfill(c) ||
            (!opt_.gpu_grade && !opt_.ram_grade && !c.grade.identity()))
            return {};
        for (const auto &e : c.effects)
            if (!video_filter(e, opt_.scale, cw_, ch_, &c, opt_.preview).empty())
                return {};
        if (!opt_.gpu_grade && !opt_.ram_grade)
            if (const Track *tr = project_.track_of(c.id); tr && !tr->lut.empty())
                return {};
    }
    FrameSource *src = nullptr;
    try {
        src = &source(c);
    } catch (const std::exception &) {
        return {};
    }
    const AVRational sar = src->sar();
    if (sar.num > 0 && sar.den > 0 && sar.num != sar.den)
        return {};
    const Placement pl = place_picture(project_, c, src->width(), src->height(), sar, opt_.scale, true);
    if (pl.w != cw_ || pl.h != ch_ || pl.x != 0 || pl.y != 0)
        return {};
    const ColourTags tags = layer_colour(c, *src);
    if (!to_working(tags, work_).empty() || is_full_range(tags))
        return {};
    const AVPixelFormat src_fmt = src->pix_fmt();
    if (src_fmt != AV_PIX_FMT_YUV420P && src_fmt != AV_PIX_FMT_YUVJ420P && src_fmt != AV_PIX_FMT_NV12)
        return {};

    const auto t0 = Clock::now();
    const AVFrame *f = nullptr;
    try {
        VideoSource *vs = keyframe_scrub_ ? dynamic_cast<VideoSource *>(src) : nullptr;
        f = vs ? vs->key_frame_at(c.source_time(t), nullptr, true) : src->frame_at(c.source_time(t));
    } catch (const std::exception &) {
        return {};
    }
    times_.decode_ms = ms_since(t0);
    if (!f)
        return {};

    const auto t1 = Clock::now();
    FramePtr out;
    const bool same = f->width == cw_ && f->height == ch_ && f->format == opt_.out_format && !const_opacity && !title;
    if (same) {
        out = ref_frame(f);
    } else {
        out = make_frame();
        out->width = cw_;
        out->height = ch_;
        out->format = opt_.out_format;
        check(av_frame_get_buffer(out.get(), 32), "fast composite");
        const int flags = (opt_.fast_scaling || opt_.scale < 0.99) ? SWS_BILINEAR : SWS_BICUBIC;
        fast_sws_ = sws_getCachedContext(fast_sws_, f->width, f->height, AVPixelFormat(f->format), cw_, ch_,
                                         opt_.out_format, flags, nullptr, nullptr, nullptr);
        if (!fast_sws_)
            return {};
        const int *coeff = sws_getCoefficients(SWS_CS_ITU709);
        const AVPixFmtDescriptor *od = av_pix_fmt_desc_get(opt_.out_format);
        const int dst_full = od && (od->flags & AV_PIX_FMT_FLAG_RGB) ? 1 : 0;
        sws_setColorspaceDetails(fast_sws_, coeff, 0, coeff, dst_full, 0, 1 << 16, 1 << 16);
        sws_scale(fast_sws_, f->data, f->linesize, 0, f->height, out->data, out->linesize);
        if (const_opacity) {
            const int a = std::clamp(int(std::lround(c.xf.opacity * 255.0)), 0, 255);
            if (opt_.out_format == AV_PIX_FMT_RGBA) {
                for (int y = 0; y < ch_; ++y) {
                    std::uint8_t *row = out->data[0] + std::ptrdiff_t(y) * out->linesize[0];
                    for (int x = 0; x < cw_; ++x) {
                        row[4 * x + 0] = std::uint8_t(row[4 * x + 0] * a / 255);
                        row[4 * x + 1] = std::uint8_t(row[4 * x + 1] * a / 255);
                        row[4 * x + 2] = std::uint8_t(row[4 * x + 2] * a / 255);
                    }
                }
            } else if (opt_.out_format == AV_PIX_FMT_YUV420P || opt_.out_format == AV_PIX_FMT_NV12) {
                for (int y = 0; y < ch_; ++y) {
                    std::uint8_t *row = out->data[0] + std::ptrdiff_t(y) * out->linesize[0];
                    for (int x = 0; x < cw_; ++x)
                        row[x] = std::uint8_t(16 + (int(row[x]) - 16) * a / 255);
                }
                const int cw2 = (cw_ + 1) / 2, ch2 = (ch_ + 1) / 2;
                if (opt_.out_format == AV_PIX_FMT_YUV420P) {
                    for (int p = 1; p <= 2; ++p)
                        for (int y = 0; y < ch2; ++y) {
                            std::uint8_t *row = out->data[p] + std::ptrdiff_t(y) * out->linesize[p];
                            for (int x = 0; x < cw2; ++x)
                                row[x] = std::uint8_t(128 + (int(row[x]) - 128) * a / 255);
                        }
                } else {
                    for (int y = 0; y < ch2; ++y) {
                        std::uint8_t *row = out->data[1] + std::ptrdiff_t(y) * out->linesize[1];
                        for (int x = 0; x < cw2; ++x) {
                            row[2 * x] = std::uint8_t(128 + (int(row[2 * x]) - 128) * a / 255);
                            row[2 * x + 1] = std::uint8_t(128 + (int(row[2 * x + 1]) - 128) * a / 255);
                        }
                    }
                }
            }
        }
        if (title) {
            const AVFrame *tf = nullptr;
            try {
                tf = still(*title);
            } catch (const std::exception &) {
                tf = nullptr;
            }
            if (tf && tf->format == AV_PIX_FMT_BGRA) {
                const int ox = int(std::lround(title->xf.x * opt_.scale));
                const int oy = int(std::lround(title->xf.y * opt_.scale));
                for (int y = 0; y < tf->height; ++y) {
                    const int dy = oy + y;
                    if (dy < 0 || dy >= ch_)
                        continue;
                    const std::uint8_t *srcp = tf->data[0] + std::ptrdiff_t(y) * tf->linesize[0];
                    std::uint8_t *dst = out->data[0] + std::ptrdiff_t(dy) * out->linesize[0];
                    for (int x = 0; x < tf->width; ++x) {
                        const int dx = ox + x;
                        if (dx < 0 || dx >= cw_)
                            continue;
                        const unsigned a = srcp[4 * x + 3];
                        if (!a)
                            continue;
                        std::uint8_t *p = dst + 4 * dx;
                        if (a == 255) {
                            p[0] = srcp[4 * x + 2];
                            p[1] = srcp[4 * x + 1];
                            p[2] = srcp[4 * x + 0];
                            p[3] = 255;
                        } else {
                            p[0] = std::uint8_t((srcp[4 * x + 2] * a + p[0] * (255 - a) + 127) / 255);
                            p[1] = std::uint8_t((srcp[4 * x + 1] * a + p[1] * (255 - a) + 127) / 255);
                            p[2] = std::uint8_t((srcp[4 * x + 0] * a + p[2] * (255 - a) + 127) / 255);
                            p[3] = 255;
                        }
                    }
                }
            }
        }
    }
    times_.graph_ms = ms_since(t1);
    out->pts = t;
    ++fast_frames_;
    if (opt_.ram_grade && opt_.effects) {
        auto lut = clip_look_lut(c, project_.track_of(c.id));
        if (!opt_.output_lut.empty())
            lut = fold_lut(lut.get(), cube_lut_ram(opt_.output_lut).get());
        if (lut) {
            if (av_frame_make_writable(out.get()) >= 0)
                apply_lut_frame(out.get(), *lut);
        }
    }
    evict(t);
    return out;
}

namespace {

// Perf round 1 (item 4): a graph description split into its filters, in
// the order avfilter_graph_parse_ptr() creates them: name (with any
// @instance) and the argument text. False for text this does not split
// safely (quotes or escapes: drawtext, file names).
struct FilterText {
    std::string name, args;
};
bool split_filters(const std::string &desc, std::vector<FilterText> &out) {
    if (desc.find_first_of("'\\") != std::string::npos)
        return false;
    std::size_t i = 0;
    while (i <= desc.size()) {
        std::size_t j = desc.find_first_of(",;", i);
        if (j == std::string::npos)
            j = desc.size();
        std::string f = desc.substr(i, j - i);
        // Labels: [a][b]filter=args[c]
        while (!f.empty() && f.front() == '[') {
            const std::size_t e = f.find(']');
            if (e == std::string::npos)
                return false;
            f.erase(0, e + 1);
        }
        while (!f.empty() && f.back() == ']') {
            const std::size_t s = f.rfind('[');
            if (s == std::string::npos)
                return false;
            f.erase(s);
        }
        if (!f.empty()) {
            const std::size_t eq = f.find('=');
            out.push_back(FilterText{f.substr(0, eq), eq == std::string::npos ? std::string() : f.substr(eq + 1)});
        }
        i = j + 1;
    }
    return true;
}

bool split_args(const std::string &args, std::vector<std::pair<std::string, std::string>> &out) {
    std::size_t i = 0;
    while (i <= args.size()) {
        std::size_t j = args.find(':', i);
        if (j == std::string::npos)
            j = args.size();
        const std::string kv = args.substr(i, j - i);
        const std::size_t eq = kv.find('=');
        if (eq == std::string::npos)
            return false;  // positional (scale=w:h): not sent as a command
        out.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        i = j + 1;
    }
    return true;
}

}  // namespace

// Perf round 1 (item 4): turn the configured graph `g` into `desc` with
// filter commands when the two differ only in values its filters take at
// run time (an effect amount, an opacity, a position). Sizes, formats,
// inputs and the order of filters must match; anything else is rebuilt.
bool Compositor::retarget(Graph &g, const std::string &desc) {
    if (!g.graph || g.names.empty())
        return false;
    if (const char *env = std::getenv("LVE_NO_GRAPH_COMMANDS"); env && *env == '1')
        return false;
    std::vector<FilterText> a, b;
    if (!split_filters(g.text, a) || !split_filters(desc, b) || a.size() != b.size() || a.size() != g.names.size())
        return false;
    struct Cmd {
        const std::string *target;
        std::string key, value;
    };
    std::vector<Cmd> cmds;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name)
            return false;
        if (a[i].args == b[i].args)
            continue;
        const std::string base = a[i].name.substr(0, a[i].name.find('@'));
        // Sizes change the links after them; buffers are the inputs.
        if (base == "buffer" || base == "scale" || base == "crop" || base == "pad" || base == "format" ||
            base == "rotate" || base == "lut3d" || base == "haldclut")
            return false;
        std::vector<std::pair<std::string, std::string>> ka, kb;
        if (!split_args(a[i].args, ka) || !split_args(b[i].args, kb) || ka.size() != kb.size())
            return false;
        for (std::size_t k = 0; k < ka.size(); ++k) {
            if (ka[k].first != kb[k].first)
                return false;
            if (ka[k].second != kb[k].second)
                cmds.push_back(Cmd{&g.names[i], kb[k].first, kb[k].second});
        }
    }
    char res[256];
    for (const auto &c : cmds) {
        res[0] = 0;
        if (avfilter_graph_send_command(g.graph, c.target->c_str(), c.key.c_str(), c.value.c_str(), res, sizeof res,
                                        0) < 0)
            return false;  // the caller rebuilds (this graph is dropped)
    }
    return true;
}

// Perf round 1 (item 6): the still in the working format, through the same
// filters the graph used to run per frame, redone only when the picture
// (or its opacity-scaled copy) changes.
const AVFrame *Compositor::preconvert(LayerInput &in, const AVFrame *f) {
    if (in.conv && in.conv_src && in.conv_src->data[0] == f->data[0] && in.conv_src->width == f->width &&
        in.conv_src->height == f->height)
        return in.conv.get();
    if (!in.conv_graph || in.conv_w != f->width || in.conv_h != f->height) {
        in.conv_graph.reset(avfilter_graph_alloc(), [](AVFilterGraph *g) { avfilter_graph_free(&g); });
        // libavfilter copies graph->nb_threads into each filter while parsing,
        // so this has to be set before avfilter_graph_parse_ptr. Stills convert
        // once; per-core slice pools would otherwise stay alive with the graph.
        in.conv_graph->nb_threads = 1;
        char desc[1024];
        std::snprintf(desc, sizeof desc,
                      "buffer@c=video_size=%dx%d:pix_fmt=%d:time_base=1/25:pixel_aspect=1/1,%s,format=%s,buffersink@k",
                      f->width, f->height, int(f->format), rgb_to_working().c_str(), av_get_pix_fmt_name(work_alpha_));
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(in.conv_graph.get(), desc, &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        check(ret, "parse still conversion");
        check(avfilter_graph_config(in.conv_graph.get(), nullptr), "configure still conversion");
        in.conv_w = f->width;
        in.conv_h = f->height;
        in.conv_pts = 0;
    }
    AVFilterContext *src = avfilter_graph_get_filter(in.conv_graph.get(), "buffer@c");
    AVFilterContext *sink = avfilter_graph_get_filter(in.conv_graph.get(), "buffersink@k");
    FramePtr copy = make_frame();
    check(av_frame_ref(copy.get(), f), "still ref");
    copy->pts = in.conv_pts++;
    check(av_buffersrc_add_frame_flags(src, copy.get(), AV_BUFFERSRC_FLAG_KEEP_REF), "still conversion in");
    FramePtr out = make_frame();
    check(av_buffersink_get_frame(sink, out.get()), "still conversion out");
    in.conv = std::move(out);
    in.conv_src = std::move(copy);  // held: its picture cannot be reused while we compare
    return in.conv.get();
}

std::unique_ptr<Compositor::Graph> Compositor::build(const std::vector<Layer> &layers, const std::string &key,
                                                     Graph *reuse) {
    auto g = std::make_unique<Graph>();
    g->key = key;
    g->graph = avfilter_graph_alloc();
    // Perf round 1 (item 14): slice threads per graph. Every filter (gblur
    // most of all) keeps buffers per thread, so all cores cost memory per
    // graph for little speed; LVE_FILTER_THREADS overrides (0 = FFmpeg's).
    g->graph->nb_threads = filter_threads();
    const char *flags = (opt_.fast_scaling || opt_.scale < 0.99) ? "bilinear" : "bicubic";
    char sws[64];
    std::snprintf(sws, sizeof sws, "flags=%s", flags);
    g->graph->scale_sws_opts = av_strdup(sws);

    std::string desc;
    char buf[1024];
    const Clip *base = layers.empty() ? nullptr : layers.front().clip;
    const bool media_base = base && base->kind == ClipKind::Media && base->fit && !rotated(*base) && !base->moves() &&
                            (layers.front().outgoing || !project_.needs_alpha(*base));
    if (!media_base) {
        LayerInput bg;
        bg.w = cw_;
        bg.h = ch_;
        bg.fmt = work_;
        g->inputs.push_back(std::move(bg));
    }
    for (std::size_t li = 0; li < layers.size(); ++li) {
        const Layer &l = layers[li];
        const Clip &c = *l.clip;
        if (c.kind != ClipKind::Adjust && !l.outgoing && li > 0 && layers[li - 1].outgoing &&
            layers[li - 1].track == l.track && c.transition > 0 &&
            is_dip(c.transition_type)) {
            // The dip's solid layer covers the incoming clip's box.
            LayerInput d;
            d.dip_for = c.id;
            d.dip_rgb = Project::dip_color(c.transition_type);
            d.fmt = work_;
            if (c.kind == ClipKind::Media) {
                FrameSource &src = source(c);
                const Placement pl = place_picture(project_, c, src.width(), src.height(), src.sar(), opt_.scale, true);
                d.w = even(pl.w);
                d.h = even(pl.h);
                d.dip_x = pl.x;
                d.dip_y = pl.y;
            } else {
                const AVFrame *f = still(c);
                d.w = even(f->width);
                d.h = even(f->height);
                if (c.kind == ClipKind::Image && c.fit) {
                    d.dip_x = (cw_ - f->width) / 2;
                    d.dip_y = (ch_ - f->height) / 2;
                } else {
                    d.dip_x = int(std::lround(c.xf.x * opt_.scale));
                    d.dip_y = int(std::lround(c.xf.y * opt_.scale));
                }
            }
            g->inputs.push_back(std::move(d));
        }
        LayerInput in;
        in.clip = c.id;
        in.outgoing = l.outgoing;
        if (c.kind == ClipKind::Adjust) {
            in.adjust = true;
            g->inputs.push_back(std::move(in));
            continue;
        }
        AVRational sar{1, 1};
        if (c.kind == ClipKind::Media) {
            FrameSource &src = source(c);
            in.w = src.width();
            in.h = src.height();
            in.fmt = src.pix_fmt();
            sar = src.sar();
            in.tags = layer_colour(c, src);
            if (opt_.effects) {
                if (const Effect *st = c.effect("stabilize"); st && st->enabled) {
                    const std::string f = video_filter(*st, opt_.scale, in.w, in.h, &c, opt_.preview);
                    in.vidstab = f.find("vidstabtransform") != std::string::npos;
                }
            }
        } else {
            const AVFrame *f = still(c);
            in.w = f->width;
            in.h = f->height;
            in.fmt = AV_PIX_FMT_BGRA;
            in.still = true;
            // Perf round 1 (item 6): a still with no effects, crop or zoom is
            // converted to the working format once (when it or its opacity
            // changes), not by the graph on every frame.
            bool fx = false;
            if (opt_.effects)
                for (const auto &e : c.effects)
                    fx |= !video_filter(e, opt_.scale, f->width, f->height, &c, opt_.preview).empty();
            const char *noconv = std::getenv("LVE_NO_STILL_PRECONVERT");
            in.preconv = !fx && !(opt_.effects && clip_crop(c).any()) && !c.has_keys("scale") &&
                         !(noconv && *noconv == '1');
            if (in.preconv)
                in.fmt = work_alpha_;
        }
        if (in.fmt == AV_PIX_FMT_NONE)
            in.fmt = work_;
        std::snprintf(buf, sizeof buf,
                      "buffer@in%zu=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d[s%zu];",
                      g->inputs.size(), in.w, in.h, int(in.fmt), project_.fps_den, project_.fps_num, sar.num, sar.den,
                      g->inputs.size());
        // Placeholder; the chain is added below once the index is known.
        in.x = sar.num;
        in.y = sar.den;
        g->inputs.push_back(std::move(in));
    }
    if (!media_base)
        desc += std::string("buffer@in0=video_size=") + std::to_string(cw_) + "x" + std::to_string(ch_) +
                ":pix_fmt=" + std::to_string(int(work_)) + ":time_base=" + std::to_string(project_.fps_den) +
                "/" + std::to_string(project_.fps_num) + ":pixel_aspect=1/1,null[b0];";

    int b = 0;  // current composite label index
    const std::size_t first = media_base ? 0 : 1;
    for (std::size_t i = first; i < g->inputs.size(); ++i) {
        LayerInput &in = g->inputs[i];
        const std::string si = std::to_string(i);
        if (in.adjust) {
            // An adjustment layer grades everything composited so far.
            const std::string f = skip_grade_ ? std::string() : grade_filter(clip_of(in.clip).grade, work_);
            if (!f.empty()) {
                std::snprintf(buf, sizeof buf, "[b%d]", b);
                desc += buf + f;
                std::snprintf(buf, sizeof buf, "[b%d];", b + 1);
                desc += buf;
                ++b;
            }
            continue;
        }
        if (in.dip_for) {
            std::snprintf(buf, sizeof buf,
                          "buffer@in%zu=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1[s%zu];"
                          "buffer@al%zu=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1[a%zu];",
                          i, in.w, in.h, int(work_), project_.fps_den, project_.fps_num, i, i, in.w, in.h,
                          int(alpha_fmt()), project_.fps_den, project_.fps_num, i);
            desc += buf;
            desc += alpha_join("[s" + si + "]", "[a" + si + "]", "[m" + si + "]", si);
            in.aw = in.w;
            in.ah = in.h;
            in.overlay = "overlay@o" + si;
            std::snprintf(buf, sizeof buf, "[b%d][m%zu]%s=x=%d:y=%d:format=%s:eof_action=repeat[b%d];", b, i,
                          in.overlay.c_str(), in.dip_x, in.dip_y, overlay_format(opt_.depth, opt_.chroma), b + 1);
            desc += buf;
            in.x = in.sent_x = in.dip_x;
            in.y = in.sent_y = in.dip_y;
            ++b;
            continue;
        }
        const Clip &c = clip_of(in.clip);
        const AVRational sar{in.x, in.y};
        const int tb_num = in.vidstab ? 1 : project_.fps_den;
        const int tb_den = in.vidstab ? 30 : project_.fps_num;
        std::snprintf(buf, sizeof buf,
                      "buffer@in%zu=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d[s%zu];", i, in.w,
                      in.h, int(in.fmt), tb_num, tb_den, sar.num, sar.den, i);
        desc += buf;

        std::string chain = "[s" + std::to_string(i) + "]";
        std::vector<std::string> parts;
        // Crop, in source pixels.
        const CropBox crop = opt_.effects ? clip_crop(c) : CropBox{};
        int sw = in.w, sh = in.h, crop_x = 0, crop_y = 0;
        if (crop.any()) {
            sw = std::max(2, int(in.w * (1 - crop.l - crop.r)) & ~1);
            sh = std::max(2, int(in.h * (1 - crop.t - crop.b)) & ~1);
            crop_x = int(in.w * crop.l) & ~1;
            crop_y = int(in.h * crop.t) & ~1;
            std::snprintf(buf, sizeof buf, "crop=%d:%d:%d:%d", sw, sh, crop_x, crop_y);
            parts.push_back(buf);
        }
        Placement pl;
        bool fx_ahead = false;
        const double zoom = in.outgoing ? 1.0 : zoom_of(c);
        // Zoom keyframes scale the placed picture about its centre.
        auto zoomed = [&](Placement &q) {
            if (zoom == 1.0)
                return false;
            const int w = std::max(2, even(q.w * zoom)), h = std::max(2, even(q.h * zoom));
            q.x -= (w - q.w) / 2;
            q.y -= (h - q.h) / 2;
            q.w = w;
            q.h = h;
            return true;
        };
        if (in.still) {
            // Stills are drawn at their final size already.
            pl.w = sw;
            pl.h = sh;
            if (c.kind == ClipKind::Image && c.fit) {
                pl.x = (cw_ - in.w) / 2 + crop_x;
                pl.y = (ch_ - in.h) / 2 + crop_y;
            } else {
                pl.x = int(std::lround(c.xf.x * opt_.scale)) + crop_x;
                pl.y = int(std::lround(c.xf.y * opt_.scale)) + crop_y;
            }
            if (zoomed(pl)) {
                std::snprintf(buf, sizeof buf, "scale=%d:%d", pl.w, pl.h);
                parts.push_back(buf);
            }
            in.built_zoom = zoom;
        } else {
            pl = place_picture(project_, c, sw, sh, sar, opt_.scale, true);
            const Placement unzoomed = pl;
            zoomed(pl);
            const std::string cs = to_working(in.tags, work_);
            // Animated zoom on a plain picture (no colour conversion, grade,
            // LUT, effects, alpha plane or rotation after the scale): the
            // graph is built once and each frame resizes the scale and
            // moves the overlay with commands, instead of a new graph per
            // frame (review-1 P5). Anything else rebuilds when the zoom
            // changes, as before.
            const Track *ztr = project_.track_of(c.id);
            // Perf round 1 (item 5): effects no longer force a rebuild per
            // zoom step. They go ahead of the scale, on the source-size
            // picture (which does not change size), when that picture is not
            // much bigger than the placed one.
            // When the source is much bigger (picture in picture), it is first
            // scaled to the size at the clip's biggest zoom; the effects run
            // there and the live scale follows.
            in.zoom_live = c.has_keys("scale") && !in.outgoing && !project_.needs_alpha(c) && !rotated(c) &&
                           cs.empty() && !(opt_.effects && clip_blurfill(c)) &&
                           (!opt_.effects || skip_grade_ ||
                            (grade_filter(c.grade, work_).empty() && (!ztr || ztr->lut.empty())));
            fx_ahead = in.zoom_live && opt_.effects && !c.effects.empty();
            if (fx_ahead) {
                int mw = sw, mh = sh;
                if (double(sw) * sh > 2.25 * double(unzoomed.w) * unzoomed.h) {
                    double maxz = 1.0;
                    if (auto k = c.keys.find("scale"); k != c.keys.end())
                        for (const Key &key : k->second)
                            maxz = std::max(maxz, std::clamp(key.v, 0.05, 10.0));
                    mw = std::min(sw, even(unzoomed.w * maxz));
                    mh = std::min(sh, even(unzoomed.h * maxz));
                    std::snprintf(buf, sizeof buf, "scale=%d:%d:%s,setsar=1", mw, mh, range_args(in.tags).c_str());
                    parts.push_back(buf);
                }
                const double fs = opt_.scale * double(mw) / std::max(1, unzoomed.w);
                for (const auto &e : c.effects) {
                    const std::string f = video_filter(e, fs, mw, mh, &c, opt_.preview);
                    if (!f.empty())
                        parts.push_back(f);
                }
            }
            in.built_zoom = zoom;
            const bool fill_blur = opt_.effects && clip_blurfill(c) && !in.outgoing;
            if (fill_blur) {
                // Cover the frame with a blurred copy, then fit the sharp
                // picture in the centre (portrait clips on a landscape film).
                const double sigma = clip_blurfill_sigma(c, opt_.scale);
                // Perf round 5B: blur the cover at 1/4 resolution (sigma scaled
                // with it) and scale back; the fill looks the same and costs less.
                const int bw = std::max(2, (cw_ / 4) & ~1), bh = std::max(2, (ch_ / 4) & ~1);
                const double bsig = std::max(0.4, sigma) / 4.0;
                std::snprintf(buf, sizeof buf,
                              "split[bfg%s][bbg%s];[bbg%s]scale=%d:%d:force_original_aspect_ratio=increase,crop=%d:%d,"
                              "scale=%d:%d,gblur=sigma=%.3f,scale=%d:%d,setsar=1[bb%s];[bfg%s]scale=%d:%d:"
                              "force_original_aspect_ratio=decrease,setsar=1[ff%s];[bb%s][ff%s]overlay=(W-w)/2:(H-h)/2",
                              si.c_str(), si.c_str(), si.c_str(), cw_, ch_, cw_, ch_, bw, bh, bsig, cw_, ch_, si.c_str(),
                              si.c_str(), cw_, ch_, si.c_str(), si.c_str(), si.c_str());
                pl.w = cw_;
                pl.h = ch_;
                pl.x = 0;
                pl.y = 0;
            } else if (in.zoom_live) {
                in.base_x = unzoomed.x;
                in.base_y = unzoomed.y;
                in.base_w = unzoomed.w;
                in.base_h = unzoomed.h;
                in.sent_w = pl.w;
                in.sent_h = pl.h;
                in.scaler = "scale@z" + si;
                std::snprintf(buf, sizeof buf, "%s=%d:%d:%s,setsar=1", in.scaler.c_str(), pl.w, pl.h,
                              range_args(in.tags).c_str());
            } else {
                // The scale also brings full-range sources to limited range;
                // the matrix, gamut and HDR conversion follow (FW1).
                std::snprintf(buf, sizeof buf, "scale=%d:%d:%s,setsar=1", pl.w, pl.h, range_args(in.tags).c_str());
            }
            parts.push_back(buf);
            if (!cs.empty())
                parts.push_back(cs);
            if (opt_.effects && !skip_grade_) {
                // The clip's LUT and grade (PW1, PW2), then its track's LUT.
                const std::string gr = grade_filter(c.grade, work_);
                if (!gr.empty())
                    parts.push_back(gr);
                const Track *tr = project_.track_of(c.id);
                if (tr && !tr->lut.empty())
                    parts.push_back(lut_filter(tr->lut, work_));
            }
            // A picture that spills past the frame (Fill, or a big custom
            // size) is cut to what shows, so the overlay and padding never
            // reach outside the frame. Not one that moves: the overlay
            // brings the hidden part in as it goes.
            if (!rotated(c) && !c.has_keys("x") && !c.has_keys("y") && !in.zoom_live &&
                (pl.x < 0 || pl.y < 0 || pl.x + pl.w > cw_ || pl.y + pl.h > ch_)) {
                const int vx = std::max(0, -pl.x) & ~1, vy = std::max(0, -pl.y) & ~1;
                const int vw = (std::min(pl.w, cw_ - pl.x) - vx) & ~1, vh = (std::min(pl.h, ch_ - pl.y) - vy) & ~1;
                if (vw >= 2 && vh >= 2) {
                    std::snprintf(buf, sizeof buf, "crop=%d:%d:%d:%d", vw, vh, vx, vy);
                    parts.push_back(buf);
                    pl.x += vx;
                    pl.y += vy;
                    pl.w = vw;
                    pl.h = vh;
                }
            }
        }
        std::vector<std::string> fx;
        if (opt_.effects && !fx_ahead)
            for (const auto &e : c.effects) {
                const std::string f = video_filter(e, opt_.scale, pl.w, pl.h, &c, opt_.preview);
                if (!f.empty())
                    fx.push_back(f);
            }
        if (opt_.effects && clip_chroma(c))
            fx.push_back(std::string("format=") + av_get_pix_fmt_name(work_alpha_));
        const bool is_base = media_base && i == 0;
        // Chroma key already carries its own alpha; a solid opacity plane
        // would alphamerge it away. Opacity below 1 is baked into that alpha.
        const bool chroma = opt_.effects && clip_chroma(c);
        const bool alpha_plane = !in.still && !in.outgoing && project_.needs_alpha(c) && !chroma;
        if (chroma && c.xf.opacity < 0.999) {
            char abuf[64];
            std::snprintf(abuf, sizeof abuf, "colorchannelmixer=aa=%.4f", std::clamp(c.xf.opacity, 0.0, 1.0));
            fx.push_back(abuf);
        }
        const bool rot = rotated(c);
        std::string joined;
        for (const auto &p : parts)
            joined += (joined.empty() ? "" : ",") + p;
        if (!in.still) {
            for (const auto &f : fx)
                joined += (joined.empty() ? "" : ",") + f;
        }
        if (joined.empty())
            joined = "null";
        // vidstabtransform looks up the transforms file by source-time PTS
        // (1/30 s, matching vidstabdetect). Overlay / framesync need every
        // branch on the compositor's sequential PTS, so remap after the
        // transform.
        if (in.vidstab) {
            std::snprintf(buf, sizeof buf, ",settb=%d/%d,setpts=N", project_.fps_den, project_.fps_num);
            joined += buf;
        }
        if (is_base) {
            std::string tail = joined;
            if (pl.w != cw_ || pl.h != ch_) {
                std::snprintf(buf, sizeof buf, ",pad=%d:%d:%d:%d:black", cw_, ch_, pl.x, pl.y);
                tail += buf;
            }
            desc += chain + tail + ",format=" + std::string(av_get_pix_fmt_name(work_)) + "[b0];";
            continue;
        }
        if (in.still && !fx.empty()) {
            // Effects on a picture with its own alpha: filter the colour, keep the alpha.
            std::string f;
            for (const auto &e : fx)
                f += (f.empty() ? "" : ",") + e;
            desc += chain + joined + ",split[e" + si + "][f" + si + "];[e" + si + "]" + f + "[g" + si + "];[f" + si +
                    "]alphaextract[h" + si + "];[g" + si + "][h" + si + "]alphamerge[c" + si + "];";
        } else {
            desc += chain + joined + "[c" + si + "];";
        }
        std::string cur = "[c" + si + "]";
        if (in.still) {
            // Stills and text are full-range RGB: convert with the working
            // matrix (not FFmpeg's BT.601 default) and keep the alpha.
            if (in.preconv)
                desc += cur + "null[k" + si + "];";  // converted already (item 6)
            else
                desc += cur + rgb_to_working() + ",format=" + av_get_pix_fmt_name(work_alpha_) + "[k" + si + "];";
            cur = "[k" + si + "]";
        }
        if (alpha_plane) {
            in.aw = pl.w;
            in.ah = pl.h;
            std::snprintf(buf, sizeof buf, "buffer@al%zu=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1[a%zu];", i, pl.w,
                          pl.h, int(alpha_fmt()), project_.fps_den, project_.fps_num, i);
            desc += buf;
            desc += alpha_join(cur, "[a" + si + "]", "[m" + si + "]", si);
            cur = "[m" + si + "]";
        }
        int x = pl.x, y = pl.y;
        if (rot) {
            int rw, rh;
            rotated_box(pl.w, pl.h, c.xf.rotation, rw, rh);
            std::snprintf(buf, sizeof buf, "%sformat=%s,rotate=a=%.6f:ow=%d:oh=%d:c=none[r%zu];", cur.c_str(),
                          av_get_pix_fmt_name(work_alpha_), c.xf.rotation * M_PI / 180.0, rw, rh, i);
            desc += buf;
            cur = "[r" + si + "]";
            x += (pl.w - rw) / 2;
            y += (pl.h - rh) / 2;
        }
        in.x = x;
        in.y = y;
        in.overlay = "overlay@o" + si;
        std::snprintf(buf, sizeof buf, "[b%d]%s%s=x=%d:y=%d:format=%s:eof_action=repeat[b%d];", b, cur.c_str(),
                      in.overlay.c_str(), x, y, overlay_format(opt_.depth, opt_.chroma), b + 1);
        desc += buf;
        in.sent_x = x;
        in.sent_y = y;
        ++b;
    }
    if (!opt_.output_lut.empty() && !skip_grade_) {
        // The output LUT (PW1): a look or a display transform on the whole
        // picture, last, in preview and export alike.
        std::snprintf(buf, sizeof buf, "[b%d]", b);
        desc += buf + lut_filter(opt_.output_lut, work_);
        std::snprintf(buf, sizeof buf, "[b%d];", b + 1);
        desc += buf;
        ++b;
    }
    const AVPixFmtDescriptor *od = av_pix_fmt_desc_get(opt_.out_format);
    if (od && (od->flags & AV_PIX_FMT_FLAG_RGB))
        // Show the picture the way players will: BT.709 limited to full-range
        // RGB (preview, scopes, image sequences).
        std::snprintf(buf, sizeof buf, "[b%d]%s,format=%s,buffersink@out", b, working_to_rgb(opt_.fast_scaling).c_str(),
                      av_get_pix_fmt_name(opt_.out_format));
    else
        std::snprintf(buf, sizeof buf, "[b%d]format=%s,buffersink@out", b, av_get_pix_fmt_name(opt_.out_format));
    desc += buf;
    if (reuse && (reuse->text == desc || retarget(*reuse, desc))) {
        // Same filters: keep the configured graph (values sent as commands).
        avfilter_graph_free(&g->graph);
        g->graph = reuse->graph;
        reuse->graph = nullptr;
        g->names = std::move(reuse->names);
        g->pts = reuse->pts;  // timestamps keep rising through the graph
        g->text = desc;
        ++graphs_retargeted_;
    } else {
        g->text = desc;
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(g->graph, desc.c_str(), &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        check(ret, "parse graph " + desc);
        check(avfilter_graph_config(g->graph, nullptr), "configure graph " + desc);
        // The parsed filters, in order (configuration appends auto_* ones).
        for (unsigned i = 0; i < g->graph->nb_filters; ++i) {
            const char *n = g->graph->filters[i]->name;
            if (n && std::strncmp(n, "auto_", 5) != 0)
                g->names.emplace_back(n);
        }
        ++graphs_built_;
    }

    for (std::size_t i = 0; i < g->inputs.size(); ++i) {
        if (g->inputs[i].adjust)
            continue;
        std::snprintf(buf, sizeof buf, "buffer@in%zu", i);
        g->inputs[i].src = avfilter_graph_get_filter(g->graph, buf);
        if (!g->inputs[i].src)
            throw AvError("lost input " + std::string(buf));
        if (g->inputs[i].aw) {
            std::snprintf(buf, sizeof buf, "buffer@al%zu", i);
            g->inputs[i].alpha = avfilter_graph_get_filter(g->graph, buf);
            if (!g->inputs[i].alpha)
                throw AvError("lost alpha input " + std::string(buf));
        }
    }
    g->sink = avfilter_graph_get_filter(g->graph, "buffersink@out");
    if (!g->sink)
        throw AvError("lost sink");
    return g;
}

int Compositor::filter_threads() {
    static const int n = [] {
        if (const char *env = std::getenv("LVE_FILTER_THREADS"); env && *env)
            return std::max(0, std::atoi(env));
        const unsigned hc = std::max(1u, std::thread::hardware_concurrency());
        return int(std::clamp(hc / 2, 1u, 4u));
    }();
    return n;
}

double Compositor::zoom_of(const Clip &c) const {
    if (!c.has_keys("scale"))
        return 1.0;
    const double z = std::clamp(c.key_value("scale", now_, 1.0), 0.05, 10.0);
    return std::round(z * 500) / 500;
}

Compositor::Graph *Compositor::graph_for(const std::vector<Layer> &layers) {
    // Perf round 1 (item 4): keyed by the layers, not the project revision;
    // after an edit the graph is checked against its new description and
    // kept (with filter commands for changed values) when it still fits.
    std::string key = skip_grade_ ? "Lsg1" : "Lsg0";
    for (const auto &l : layers)
        key += "|" + std::to_string(l.clip->id) + (l.outgoing ? "o" : "");
    const std::uint64_t rev = project_.revision();
    Graph *stale = nullptr;
    // A layer whose zoom is baked into the graph needs a graph built at this
    // zoom; live-zoom layers follow it with commands (see render()).
    auto zoom_ok = [&](const Graph &g) {
        for (const auto &in : g.inputs) {
            if (in.zoom_live || in.adjust || in.dip_for || in.clip == 0 || in.outgoing)
                continue;
            const Clip &c = clip_of(in.clip);
            if (c.has_keys("scale") && zoom_of(c) != in.built_zoom)
                return false;
        }
        return true;
    };
    for (auto it = graphs_.begin(); it != graphs_.end(); ++it) {
        if ((*it)->key == key) {
            if ((*it)->rev == rev && zoom_ok(**it)) {
                graphs_.splice(graphs_.begin(), graphs_, it);
                return graphs_.front().get();
            }
            stale = it->get();
            break;
        }
    }
    auto t0 = Clock::now();
    std::unique_ptr<Graph> g;
    auto drop_stale = [&] {
        if (stale)
            graphs_.remove_if([&](const std::unique_ptr<Graph> &x) { return x.get() == stale; });
        stale = nullptr;
    };
    try {
        try {
            g = build(layers, key, stale);
        } catch (...) {
            drop_stale();
            throw;
        }
        drop_stale();
    } catch (const std::exception &e) {
        // An effect FFmpeg refused: show the picture without effects rather
        // than nothing.
        std::fprintf(stderr, "lunduke-video-editor: %s\n", e.what());
        const bool had = opt_.effects;
        opt_.effects = false;
        try {
            g = build(layers, key);
        } catch (...) {
            opt_.effects = had;
            throw;
        }
        opt_.effects = had;
    }
    g->rev = rev;
    graphs_.push_front(std::move(g));
    times_.build_ms = ms_since(t0);
    while (graphs_.size() > kMaxGraphs)
        graphs_.pop_back();
    return graphs_.front().get();
}

std::string Compositor::describe(Micros t) {
    now_ = t;
    const auto layers = usable(with_views(project_.layers_at(t)));
    gpu_grade_frame(layers, t);
    return graph_for(layers)->text;
}

const Clip &Compositor::clip_of(int id) const {
    auto it = views_.find(id);
    return it != views_.end() ? it->second : *project_.clip(id);
}

std::vector<Layer> Compositor::with_views(std::vector<Layer> layers) {
    views_.clear();  // only this frame's layers point at views
    for (auto &l : layers)
        if (l.track && l.track->captions && l.clip->kind == ClipKind::Text) {
            Clip &v = views_[l.clip->id];
            v = caption_view(project_, *l.track, *l.clip);
            l.clip = &v;
        }
    return layers;
}

bool Compositor::gpu_grade_frame(const std::vector<Layer> &layers, Micros t) {
    preview_lut_.reset();
    preview_lut_b_.reset();
    preview_lut_post_.reset();
    preview_layer_a_.reset();
    preview_layer_b_.reset();
    preview_alpha_a_.reset();
    preview_alpha_b_.reset();
    preview_layers_.clear();
    preview_layer_luts_.clear();
    preview_mix_ = 0;
    mixed_gpu_ = false;
    skip_grade_ = opt_.ram_grade && opt_.depth <= 8 && opt_.effects;
    if ((!opt_.gpu_grade && !skip_grade_) || !opt_.effects)
        return false;
    if (skip_grade_ && !opt_.gpu_grade)
        return true;
    auto look = preview_composite_lut(project_, t, opt_.output_lut);
    // preview_composite_lut returns null when two clips disagree; an empty
    // look with a grade that failed to bake also stays on the CPU path.
    bool any = !opt_.output_lut.empty();
    Grade first;
    bool have = false;
    std::string track;
    const Clip *clip_a = nullptr, *clip_b = nullptr;
    const Track *tr_a = nullptr, *tr_b = nullptr;
    for (const auto &l : layers) {
        if (!l.clip)
            continue;
        if (l.clip->kind == ClipKind::Adjust && !l.clip->grade.identity())
            any = true;
        if (l.clip->kind != ClipKind::Media && l.clip->kind != ClipKind::Image)
            continue;
        const Track *tr = l.track;
        const std::string tl = tr ? tr->lut : std::string();
        if (!have) {
            have = true;
            first = l.clip->grade;
            track = tl;
            clip_a = l.clip;
            tr_a = tr;
            any |= !first.identity() || !tl.empty();
        } else if (l.clip->grade != first || tl != track) {
            clip_b = l.clip;
            tr_b = tr;
            any = true;
        }
    }
    if (clip_a && clip_b) {
        // Per-layer GPU looks: keep grades off the graph (no CPU lut3d).
        // Output LUT and adjustment layers apply after the composite.
        auto bake = [&](const Clip *c, const Track *tr) -> std::shared_ptr<const Lut3D> {
            if (!c)
                return {};
            return clip_look_lut(*c, tr);
        };
        preview_lut_ = bake(clip_a, tr_a);
        preview_lut_b_ = bake(clip_b, tr_b);
        for (const auto &l : layers) {
            if (l.clip && l.clip->kind == ClipKind::Adjust && !l.clip->grade.identity())
                preview_lut_post_ = fold_lut(preview_lut_post_.get(), bake_lut_ram(l.clip->grade).get());
        }
        if (!opt_.output_lut.empty())
            preview_lut_post_ = fold_lut(preview_lut_post_.get(), cube_lut_ram(opt_.output_lut).get());
        skip_grade_ = true;
        int media_n = 0;
        for (const auto &l : layers)
            if (l.clip && (l.clip->kind == ClipKind::Media || l.clip->kind == ClipKind::Image))
                ++media_n;
        mixed_gpu_ = media_n == 2 && mixed_gpu_safe(layers);
        preview_mix_ = 0.5;
        if (clip_b->transition > 0) {
            const double p = project_.transition_progress(*clip_b, t);
            if (p >= 0)
                preview_mix_ = p;
        }
        if (!mixed_gpu_) {
            // Titles, captions, chroma, CRT curve/glow and other fallbacks
            // cannot use the two-layer GPU mix. Grade each clip in the graph
            // and leave the preview LUTs empty so the panel does not apply
            // clip A's look to the whole composited frame.
            preview_lut_.reset();
            preview_lut_b_.reset();
            preview_lut_post_.reset();
            skip_grade_ = false;
        }
        return true;
    }
    if (!any)
        return true;  // nothing to grade; skip_grade stays false (no LUT)
    if (!look)
        return false;
    preview_lut_ = std::move(look);
    skip_grade_ = true;
    return true;
}

FramePtr Compositor::place_layer_rgba(const Layer &layer, Micros t) {
    if (!layer.clip)
        return {};
    const Clip &c = *layer.clip;
    const AVFrame *f = nullptr;
    AVRational sar{1, 1};
    try {
        if (c.kind == ClipKind::Media) {
            FrameSource &src = source(c);
            f = src.frame_at(c.source_time(t));
            sar = src.sar();
        } else if (c.kind == ClipKind::Image) {
            f = still(c);
        }
    } catch (const std::exception &) {
        return {};
    }
    if (!f)
        return {};
    FramePtr out = make_frame();
    out->width = cw_;
    out->height = ch_;
    out->format = AV_PIX_FMT_RGBA;
    if (av_frame_get_buffer(out.get(), 32) < 0)
        return {};
    for (int y = 0; y < ch_; ++y)
        std::memset(out->data[0] + std::ptrdiff_t(y) * out->linesize[0], 0, std::size_t(cw_) * 4);
    FramePtr rgba = make_frame();
    rgba->width = f->width;
    rgba->height = f->height;
    rgba->format = AV_PIX_FMT_RGBA;
    if (av_frame_get_buffer(rgba.get(), 32) < 0)
        return {};
    place_sws_ = sws_getCachedContext(place_sws_, f->width, f->height, AVPixelFormat(f->format), f->width, f->height,
                                      AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!place_sws_)
        return {};
    sws_scale(place_sws_, f->data, f->linesize, 0, f->height, rgba->data, rgba->linesize);

    Placement pl = place_picture(project_, c, rgba->width, rgba->height, sar, opt_.scale, c.kind == ClipKind::Media);
    if (c.kind == ClipKind::Image && !c.fit) {
        pl.w = std::max(2, int(std::lround(rgba->width * c.xf.scale * opt_.scale)));
        pl.h = std::max(2, int(std::lround(rgba->height * c.xf.scale * opt_.scale)));
        pl.x = int(std::lround(c.xf.x * opt_.scale));
        pl.y = int(std::lround(c.xf.y * opt_.scale));
    }
    const double zoom = layer.outgoing ? 1.0 : zoom_of(c);
    if (zoom != 1.0) {
        const int w = std::max(2, even(pl.w * zoom)), h = std::max(2, even(pl.h * zoom));
        pl.x -= (w - pl.w) / 2;
        pl.y -= (h - pl.h) / 2;
        pl.w = w;
        pl.h = h;
    }
    const LayerState st = project_.layer_state(layer, t);
    pl.x += int(std::lround(st.dx * opt_.scale));
    pl.y += int(std::lround(st.dy * opt_.scale));
    const int dw = std::max(2, pl.w), dh = std::max(2, pl.h);
    FramePtr scaled = make_frame();
    scaled->width = dw;
    scaled->height = dh;
    scaled->format = AV_PIX_FMT_RGBA;
    if (av_frame_get_buffer(scaled.get(), 32) < 0)
        return {};
    place_scale_sws_ = sws_getCachedContext(place_scale_sws_, rgba->width, rgba->height, AV_PIX_FMT_RGBA, dw, dh,
                                            AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (place_scale_sws_)
        sws_scale(place_scale_sws_, rgba->data, rgba->linesize, 0, rgba->height, scaled->data, scaled->linesize);
    const int alpha = std::clamp(int(std::lround(st.alpha * 255.0)), 0, 255);
    std::vector<std::uint8_t> wipe;
    wipe_row(wipe, dw, alpha, st.wipe);
    for (int y = 0; y < dh; ++y) {
        const int dy = pl.y + y;
        if (dy < 0 || dy >= ch_)
            continue;
        const std::uint8_t *src = scaled->data[0] + std::ptrdiff_t(y) * scaled->linesize[0];
        std::uint8_t *dst = out->data[0] + std::ptrdiff_t(dy) * out->linesize[0];
        for (int x = 0; x < dw; ++x) {
            const int dx = pl.x + x;
            if (dx < 0 || dx >= cw_)
                continue;
            dst[4 * dx + 0] = src[4 * x + 0];
            dst[4 * dx + 1] = src[4 * x + 1];
            dst[4 * dx + 2] = src[4 * x + 2];
            const int sa = (int(src[4 * x + 3]) * wipe[std::size_t(x)] + 127) / 255;
            dst[4 * dx + 3] = std::uint8_t(sa);
        }
    }
    return out;
}

void Compositor::capture_mixed_layers(const std::vector<Layer> &layers, Micros t, const FramePtr &composite) {
    preview_layer_a_.reset();
    preview_layer_b_.reset();
    preview_alpha_a_.reset();
    preview_alpha_b_.reset();
    preview_layers_.clear();
    preview_layer_luts_.clear();
    if (!opt_.gpu_grade || !preview_lut_b_)
        return;
    for (const auto &l : layers) {
        if (!l.clip || (l.clip->kind != ClipKind::Media && l.clip->kind != ClipKind::Image))
            continue;
        FramePtr pic = place_layer_rgba(l, t);
        preview_layers_.push_back(std::move(pic));
        preview_layer_luts_.push_back(clip_look_lut(*l.clip, l.track));
    }
    auto split_yuv = [&](const FramePtr &rgba, FramePtr &alpha) -> FramePtr {
        alpha.reset();
        if (!rgba)
            return {};
        FramePtr yuv = make_frame();
        yuv->width = rgba->width;
        yuv->height = rgba->height;
        yuv->format = AV_PIX_FMT_YUV420P;
        if (av_frame_get_buffer(yuv.get(), 32) < 0)
            return ref_frame(rgba.get());
        place_sws_ = sws_getCachedContext(place_sws_, rgba->width, rgba->height, AV_PIX_FMT_RGBA, rgba->width,
                                          rgba->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!place_sws_)
            return ref_frame(rgba.get());
        sws_scale(place_sws_, rgba->data, rgba->linesize, 0, rgba->height, yuv->data, yuv->linesize);
        alpha = make_frame();
        alpha->width = rgba->width;
        alpha->height = rgba->height;
        alpha->format = AV_PIX_FMT_GRAY8;
        if (av_frame_get_buffer(alpha.get(), 32) < 0) {
            alpha.reset();
            return yuv;
        }
        for (int y = 0; y < rgba->height; ++y) {
            const std::uint8_t *src = rgba->data[0] + std::ptrdiff_t(y) * rgba->linesize[0];
            std::uint8_t *dst = alpha->data[0] + std::ptrdiff_t(y) * alpha->linesize[0];
            for (int x = 0; x < rgba->width; ++x)
                dst[x] = src[4 * x + 3];
        }
        return yuv;
    };
    if (!preview_layers_.empty() && preview_layers_.front())
        preview_layer_a_ = split_yuv(preview_layers_.front(), preview_alpha_a_);
    if (preview_layers_.size() >= 2 && preview_layers_[1])
        preview_layer_b_ = split_yuv(preview_layers_[1], preview_alpha_b_);
    mixed_gpu_ = preview_layers_.size() == 2 && preview_layer_a_ && preview_layer_b_ && mixed_gpu_safe(layers);
    (void)composite;
}

static void over_rgba(AVFrame *dst, const AVFrame *src) {
    if (!dst || !src || dst->width != src->width || dst->height != src->height)
        return;
    for (int y = 0; y < dst->height; ++y) {
        std::uint8_t *d = dst->data[0] + std::ptrdiff_t(y) * dst->linesize[0];
        const std::uint8_t *s = src->data[0] + std::ptrdiff_t(y) * src->linesize[0];
        for (int x = 0; x < dst->width; ++x) {
            const int sa = s[4 * x + 3];
            if (sa <= 0)
                continue;
            if (sa >= 255) {
                d[4 * x + 0] = s[4 * x + 0];
                d[4 * x + 1] = s[4 * x + 1];
                d[4 * x + 2] = s[4 * x + 2];
                d[4 * x + 3] = 255;
                continue;
            }
            const int ia = 255 - sa;
            for (int c = 0; c < 3; ++c)
                d[4 * x + c] = std::uint8_t((s[4 * x + c] * sa + d[4 * x + c] * ia + 127) / 255);
            d[4 * x + 3] = 255;
        }
    }
}

FramePtr composite_graded_layers(const std::vector<FramePtr> &layers,
                                 const std::vector<std::shared_ptr<const Lut3D>> &luts, int w, int h,
                                 const Lut3D *post) {
    if (layers.empty() || w <= 0 || h <= 0)
        return {};
    FramePtr out = make_frame();
    out->width = w;
    out->height = h;
    out->format = AV_PIX_FMT_RGBA;
    if (av_frame_get_buffer(out.get(), 32) < 0)
        return {};
    for (int y = 0; y < h; ++y) {
        std::uint8_t *d = out->data[0] + std::ptrdiff_t(y) * out->linesize[0];
        for (int x = 0; x < w; ++x) {
            d[4 * x + 0] = d[4 * x + 1] = d[4 * x + 2] = 0;
            d[4 * x + 3] = 255;
        }
    }
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (!layers[i])
            continue;
        FramePtr pic = ref_frame(layers[i].get());
        if (av_frame_make_writable(pic.get()) < 0)
            continue;
        if (i < luts.size() && luts[i])
            apply_lut_frame(pic.get(), *luts[i]);
        over_rgba(out.get(), pic.get());
    }
    if (post)
        apply_lut_frame(out.get(), *post);
    return out;
}


static FramePtr grade_layer_frame(FramePtr f, const Lut3D *lut) {
    if (!f || !lut)
        return f;
    // Reuse one writable buffer per thread instead of cloning every layer.
    thread_local FramePtr scratch;
    if (!scratch || scratch->width != f->width || scratch->height != f->height || scratch->format != f->format) {
        scratch = make_frame();
        scratch->width = f->width;
        scratch->height = f->height;
        scratch->format = f->format;
        if (av_frame_get_buffer(scratch.get(), 32) < 0)
            return f;
    } else if (av_frame_make_writable(scratch.get()) < 0) {
        return f;
    }
    if (av_frame_copy(scratch.get(), f.get()) < 0)
        return f;
    av_frame_copy_props(scratch.get(), f.get());
    if (!apply_lut_frame(scratch.get(), *lut))
        return f;
    FramePtr out = make_frame();
    if (av_frame_ref(out.get(), scratch.get()) < 0)
        return f;
    out->pts = f->pts;
    return out;
}

FramePtr Compositor::render(Micros t) {
    times_ = RenderTimes{};
    now_ = t;
    const auto layers = usable(with_views(project_.layers_at(t)));
    gpu_grade_frame(layers, t);
    // Mixed-grade GPU preview: decode and place each layer once. The GL
    // shader grades and blends; composite_graded_layers is the fallback
    // picture when shaders are off.
    if (opt_.gpu_grade && mixed_gpu_ && preview_lut_b_) {
        capture_mixed_layers(layers, t, {});
        if (preview_layers_.size() >= 2) {
            if (FramePtr mixed = composite_graded_layers(preview_layers_, preview_layer_luts_, cw_, ch_,
                                                         preview_lut_post_.get())) {
                mixed->pts = t;
                evict(t);
                return mixed;
            }
        }
    }
    if (FramePtr fast = try_fast(layers, t)) {
        finish_scanlines(fast, layers);
        return fast;
    }
    if (FramePtr fx = try_fx(layers, t)) {
        finish_scanlines(fx, layers);
        return fx;
    }
    Graph *g = nullptr;
    try {
        g = graph_for(layers);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "lunduke-video-editor: render: %s\n", e.what());
        FramePtr out = conform(black_.get(), cw_, ch_, opt_.out_format);
        out->pts = t;
        return out;
    }

    auto t0 = Clock::now();
    std::vector<FramePtr> frames(g->inputs.size());
    std::vector<const AVFrame *> predecoded(g->inputs.size(), nullptr);
    {
        struct Job {
            std::size_t i = 0;
            FrameSource *src = nullptr;
            Micros t = 0;
            bool key = false;
        };
        std::vector<Job> jobs;
        for (std::size_t i = 0; i < g->inputs.size(); ++i) {
            LayerInput &in = g->inputs[i];
            if (in.adjust || in.still || in.clip == 0 || in.dip_for)
                continue;
            const Clip &c = clip_of(in.clip);
            if (c.kind != ClipKind::Media)
                continue;
            try {
                jobs.push_back({i, &source(c), c.source_time(t), keyframe_scrub_});
            } catch (const std::exception &) {
            }
        }
        auto run = [](Job job) -> const AVFrame * {
            try {
                VideoSource *vs = job.key ? dynamic_cast<VideoSource *>(job.src) : nullptr;
                return vs ? vs->key_frame_at(job.t, nullptr, true) : job.src->frame_at(job.t);
            } catch (const std::exception &) {
                return nullptr;
            }
        };
        if (jobs.size() >= 2) {
            std::vector<const AVFrame *> got(jobs.size(), nullptr);
            pool_.run_n(int(jobs.size()), [&](int k) { got[std::size_t(k)] = run(jobs[std::size_t(k)]); });
            for (std::size_t k = 0; k < jobs.size(); ++k)
                predecoded[jobs[k].i] = got[k];
            ++layer_pool_jobs_;
        } else if (jobs.size() == 1) {
            predecoded[jobs[0].i] = run(jobs[0]);
        }
    }
    for (std::size_t i = 0; i < g->inputs.size(); ++i) {
        LayerInput &in = g->inputs[i];
        if (in.adjust)
            continue;
        const AVFrame *f = nullptr;
        // Fill the alpha plane for opacity a (0..255) and a wipe (1 = none),
        // only when they changed since the last frame.
        auto fill_alpha = [&](int a, double wipe) {
            const std::int64_t key = a + 256 * std::int64_t(wipe_edge(wipe) + 1);
            if (!in.alpha || key == in.alpha_key)
                return;
            if (!in.alpha_frame || in.alpha_frame->width != in.aw || in.alpha_frame->height != in.ah ||
                in.alpha_frame->format != alpha_fmt()) {
                in.alpha_frame = make_frame();
                in.alpha_frame->width = in.aw;
                in.alpha_frame->height = in.ah;
                in.alpha_frame->format = alpha_fmt();
                check(av_frame_get_buffer(in.alpha_frame.get(), 0), "alpha plane");
            } else {
                check(av_frame_make_writable(in.alpha_frame.get()), "alpha writable");
            }
            std::vector<std::uint8_t> row;
            wipe_row(row, in.aw, a, wipe);
            if (opt_.depth > 8) {
                std::vector<std::uint16_t> row16(row.size());
                for (std::size_t x = 0; x < row.size(); ++x)
                    row16[x] = std::uint16_t((row[x] * 1023 + 127) / 255);
                for (int y = 0; y < in.ah; ++y)
                    std::memcpy(in.alpha_frame->data[0] + std::ptrdiff_t(y) * in.alpha_frame->linesize[0],
                                row16.data(), std::size_t(in.aw) * 2);
            } else {
                for (int y = 0; y < in.ah; ++y)
                    std::memcpy(in.alpha_frame->data[0] + std::ptrdiff_t(y) * in.alpha_frame->linesize[0], row.data(),
                                std::size_t(in.aw));
            }
            in.alpha_key = key;
        };
        if (in.dip_for) {
            if (!in.solid)
                in.solid = solid_frame(in.w, in.h, work_, in.dip_rgb);
            f = in.solid.get();
            const Clip *inc = &clip_of(in.dip_for);
            fill_alpha(inc ? int(std::lround(project_.dip_alpha(*inc, t) * 255)) : 0, 1.0);
        } else if (in.clip == 0) {
            f = black_.get();
        } else {
            const Clip &c = clip_of(in.clip);
            if (in.still) {
                try {
                    f = still(c);
                } catch (...) {
                    f = nullptr;
                }
            } else {
                if (predecoded[i]) {
                    f = predecoded[i];
                } else {
                    try {
                        FrameSource &fs = source(c);
                        VideoSource *vs = keyframe_scrub_ ? dynamic_cast<VideoSource *>(&fs) : nullptr;
                        // Item 10: while scrubbing, the keyframe at or before the time.
                        // Round 2: keep the decoder so the exact frame can walk forward.
                        f = vs ? vs->key_frame_at(c.source_time(t), nullptr, true) : fs.frame_at(c.source_time(t));
                    } catch (const std::exception &e) {
                        std::fprintf(stderr, "lunduke-video-editor: decode %s: %s\n", c.path.c_str(), e.what());
                    }
                }
            }
            const LayerState st = project_.layer_state(Layer{nullptr, &c, in.outgoing}, t);
            // Opacity (and a wipe's soft edge) for this frame.
            const int a = int(std::lround(st.alpha * 255));
            fill_alpha(a, st.wipe);
            if (in.still && f && (a < 255 || st.wipe < 1.0)) {
                const std::int64_t key = a + 256 * std::int64_t(wipe_edge(st.wipe) + 1);
                if (key != in.still_key || !in.still_scaled) {
                    in.still_scaled = make_frame();
                    av_frame_ref(in.still_scaled.get(), f);
                    av_frame_make_writable(in.still_scaled.get());
                    std::vector<std::uint8_t> mask;
                    wipe_row(mask, f->width, a, st.wipe);
                    for (int y = 0; y < f->height; ++y) {
                        std::uint8_t *row = in.still_scaled->data[0] + std::ptrdiff_t(y) * in.still_scaled->linesize[0];
                        for (int x = 0; x < f->width; ++x)
                            row[4 * x + 3] = std::uint8_t((row[4 * x + 3] * mask[std::size_t(x)] + 127) / 255);
                    }
                    in.still_key = key;
                }
                f = in.still_scaled.get();
            }
            if (in.still && in.preconv && f)
                f = preconvert(in, f);
            // Live zoom (P5): resize the scale and keep the picture centred.
            if (in.zoom_live && !in.scaler.empty()) {
                const double z = zoom_of(c);
                const int w = std::max(2, even(in.base_w * z)), h = std::max(2, even(in.base_h * z));
                if (w != in.sent_w || h != in.sent_h) {
                    char v[32];
                    std::snprintf(v, sizeof v, "%d", w);
                    avfilter_graph_send_command(g->graph, in.scaler.c_str(), "w", v, nullptr, 0, 0);
                    std::snprintf(v, sizeof v, "%d", h);
                    avfilter_graph_send_command(g->graph, in.scaler.c_str(), "h", v, nullptr, 0, 0);
                    in.sent_w = w;
                    in.sent_h = h;
                }
                in.x = in.base_x - (w - in.base_w) / 2;
                in.y = in.base_y - (h - in.base_h) / 2;
            }
            // Text animation moves the overlay.
            if (!in.overlay.empty()) {
                const int x = in.x + int(std::lround(st.dx * opt_.scale));
                const int y = in.y + int(std::lround(st.dy * opt_.scale));
                if (x != in.sent_x || y != in.sent_y) {
                    char v[32];
                    std::snprintf(v, sizeof v, "%d", x);
                    avfilter_graph_send_command(g->graph, in.overlay.c_str(), "x", v, nullptr, 0, 0);
                    std::snprintf(v, sizeof v, "%d", y);
                    avfilter_graph_send_command(g->graph, in.overlay.c_str(), "y", v, nullptr, 0, 0);
                    in.sent_x = x;
                    in.sent_y = y;
                }
            }
        }
        if (!f || f->width != in.w || f->height != in.h || f->format != in.fmt) {
            // Missing frame or a mid-stream size change: give the graph what it was built for.
            frames[i] = conform(f ? f : black_.get(), in.w, in.h, in.fmt);
        } else {
            frames[i] = ref_frame(f);
        }
        if (opt_.ram_grade && opt_.effects && skip_grade_ && in.clip && !in.adjust && !in.dip_for) {
            const Clip &c = clip_of(in.clip);
            if (c.kind == ClipKind::Media || c.kind == ClipKind::Image) {
                auto lut = clip_look_lut(c, project_.track_of(c.id));
                frames[i] = grade_layer_frame(std::move(frames[i]), lut.get());
            }
        }
    }
    times_.decode_ms = ms_since(t0);

    t0 = Clock::now();
    auto push_all = [&](std::int64_t pts, Micros timeline_t) {
        for (std::size_t i = 0; i < g->inputs.size(); ++i) {
            if (g->inputs[i].adjust)
                continue;
            FramePtr f = ref_frame(frames[i].get());
            std::int64_t use = pts;
            if (g->inputs[i].vidstab && g->inputs[i].clip) {
                const Clip &c = clip_of(g->inputs[i].clip);
                use = av_rescale(c.source_time(timeline_t), 30, kSecond);
            }
            f->pts = use;
            const std::int64_t alpha_pts = pts;
            f->pict_type = AV_PICTURE_TYPE_NONE;
            // The graph is built without colour tags (the output conversion
            // states BT.709); untagged frames keep buffersrc from warning
            // about "changing" properties.
            f->colorspace = AVCOL_SPC_UNSPECIFIED;
            f->color_range = AVCOL_RANGE_UNSPECIFIED;
            check(av_buffersrc_add_frame_flags(g->inputs[i].src, f.get(), AV_BUFFERSRC_FLAG_KEEP_REF), "push frame");
            if (g->inputs[i].alpha) {
                FramePtr a = ref_frame(g->inputs[i].alpha_frame.get());
                a->pts = alpha_pts;
                check(av_buffersrc_add_frame_flags(g->inputs[i].alpha, a.get(), AV_BUFFERSRC_FLAG_KEEP_REF),
                      "push alpha");
            }
        }
    };
    FramePtr out = make_frame();
    int ret;
    try {
        push_all(g->pts++, t);
        ret = av_buffersink_get_frame(g->sink, out.get());
        for (int tries = 0; ret == AVERROR(EAGAIN) && tries < 3; ++tries) {
            // Some filters (framesync) wait for one more frame. Feed a repeat
            // and take the first output.
            push_all(g->pts++, t);
            ret = av_buffersink_get_frame(g->sink, out.get());
        }
        check(ret, "pull frame");
    } catch (const std::exception &e) {
        std::fprintf(stderr, "lunduke-video-editor: render: %s\n", e.what());
        // Drop the graph so the next frame builds a fresh one.
        graphs_.remove_if([&](const std::unique_ptr<Graph> &x) { return x.get() == g; });
        out = conform(black_.get(), cw_, ch_, opt_.out_format);
        out->pts = t;
        return out;
    }
    // Drain anything extra so the next call starts clean.
    for (FramePtr extra = make_frame(); av_buffersink_get_frame(g->sink, extra.get()) >= 0; av_frame_unref(extra.get())) {
    }
    times_.graph_ms = ms_since(t0);
    out->pts = t;
    if (!(opt_.gpu_grade && mixed_gpu_ && preview_layers_.size() >= 2)) {
        capture_mixed_layers(layers, t, out);
        if (mixed_gpu_ && preview_layers_.size() >= 2) {
            if (FramePtr mixed = composite_graded_layers(preview_layers_, preview_layer_luts_, cw_, ch_,
                                                         preview_lut_post_.get())) {
                mixed->pts = t;
                out = std::move(mixed);
            }
        }
    }
    if (opt_.ram_grade && opt_.effects && skip_grade_) {
        std::shared_ptr<const Lut3D> look;
        for (const auto &l : layers) {
            if (l.clip && l.clip->kind == ClipKind::Adjust && !l.clip->grade.identity())
                look = fold_lut(look.get(), bake_lut_ram(l.clip->grade).get());
        }
        if (!opt_.output_lut.empty())
            look = fold_lut(look.get(), cube_lut_ram(opt_.output_lut).get());
        if (look) {
            FramePtr graded = make_frame();
            if (av_frame_ref(graded.get(), out.get()) >= 0 && av_frame_make_writable(graded.get()) >= 0 &&
                apply_lut_frame(graded.get(), *look)) {
                graded->pts = t;
                out = std::move(graded);
            }
        }
    }
    finish_scanlines(out, layers);
    evict(t);
    return out;
}

void Compositor::finish_scanlines(FramePtr &out, const std::vector<Layer> &layers) {
    if (!out || !opt_.effects)
        return;
    // Preview GPU applies scanlines in the shader; CPU / export bake them here.
    if (opt_.preview && opt_.gpu_grade)
        return;
    double scan = 0;
    for (const auto &l : layers)
        if (l.clip)
            scan = std::max(scan, clip_crt_scan(*l.clip));
    if (scan > 0.01)
        apply_crt_scanlines(out.get(), scan);
}

FramePtr Compositor::try_fx(const std::vector<Layer> &layers, Micros t) {
    if (const char *off = std::getenv("LVE_NO_FX_FAST"); off && *off == '1')
        return {};
    if (!opt_.effects || opt_.depth != 8 || opt_.chroma != 420)
        return {};
    std::vector<const Layer *> media;
    for (const auto &l : layers) {
        if (!l.clip)
            continue;
        if (l.clip->kind != ClipKind::Media || l.outgoing)
            return {};
        media.push_back(&l);
    }
    if (media.empty() || media.size() > 2)
        return {};
    const Clip *keyed = nullptr;
    int keyed_i = -1;
    for (int i = 0; i < int(media.size()); ++i) {
        if (!clip_chroma(*media[std::size_t(i)]->clip))
            continue;
        if (keyed)
            return {};
        keyed = media[std::size_t(i)]->clip;
        keyed_i = i;
    }
    // Only a top-layer key over at most one plain background stays on this path.
    if (!keyed || keyed_i != int(media.size()) - 1)
        return {};
    const Clip *back = media.size() == 2 ? media[0]->clip : nullptr;
    auto eligible = [&](const Clip &c, bool is_keyed) {
        if (!c.fit || rotated(c) || c.moves() || c.transition > 0 || c.has_keys("scale") || c.has_keys("opacity"))
            return false;
        if (c.xf.opacity < 0.999 || clip_crop(c).any() || clip_blurfill(c) || !c.grade.identity())
            return false;
        if (const Track *tr = project_.track_of(c.id); tr && !tr->lut.empty())
            return false;
        for (const auto &e : c.effects) {
            if (!e.enabled)
                continue;
            if (is_keyed && e.type == "chroma")
                continue;
            if (e.type == "crt") {
                if (!is_keyed)
                    return false;
                if (effect_value(e, "curve") > 0.5 || effect_value(e, "glow") > 0.5)
                    return false;
                continue;
            }
            if (e.type == "fade" || e.type == "crop")
                return false;
            if (!video_filter(e, opt_.scale, cw_, ch_, &c, opt_.preview).empty())
                return false;
        }
        return true;
    };
    if (!eligible(*keyed, true) || (back && !eligible(*back, false)))
        return {};
    try {
        auto fitted = [&](const Clip &c, AVPixelFormat fmt) -> FramePtr {
            FrameSource &src = source(c);
            const AVRational sar = src.sar();
            if (sar.num > 0 && sar.den > 0 && sar.num != sar.den)
                return {};
            const Placement pl = place_picture(project_, c, src.width(), src.height(), sar, opt_.scale, true);
            if (pl.w != cw_ || pl.h != ch_ || pl.x != 0 || pl.y != 0)
                return {};
            return conform(src.frame_at(c.source_time(t)), cw_, ch_, fmt);
        };
        FramePtr under;
        const AVPixelFormat out_fmt = opt_.out_format == AV_PIX_FMT_RGBA ? AV_PIX_FMT_RGBA : AV_PIX_FMT_YUV420P;
        if (back) {
            under = fitted(*back, out_fmt);
            if (!under)
                return {};
        } else {
            under = conform(black_.get(), cw_, ch_, out_fmt);
        }
        FramePtr yuv = fitted(*keyed, AV_PIX_FMT_YUV420P);
        if (!yuv)
            return {};
        FramePtr yuva = make_frame();
        yuva->width = cw_;
        yuva->height = ch_;
        yuva->format = AV_PIX_FMT_YUVA420P;
        if (av_frame_get_buffer(yuva.get(), 32) < 0)
            return {};
        for (int p = 0; p < 3; ++p) {
            const int hh = p == 0 ? ch_ : (ch_ + 1) / 2;
            const int ww = p == 0 ? cw_ : (cw_ + 1) / 2;
            for (int y = 0; y < hh; ++y)
                std::memcpy(yuva->data[p] + std::ptrdiff_t(y) * yuva->linesize[p],
                            yuv->data[p] + std::ptrdiff_t(y) * yuv->linesize[p], std::size_t(ww));
        }
        const Effect *ce = keyed->effect("chroma");
        if (!ce || !apply_chroma_yuva(yuva.get(), *ce))
            return {};
        if (av_frame_make_writable(under.get()) < 0)
            return {};
        if (out_fmt == AV_PIX_FMT_RGBA) {
            FramePtr over = make_frame();
            over->width = cw_;
            over->height = ch_;
            over->format = AV_PIX_FMT_RGBA;
            if (av_frame_get_buffer(over.get(), 32) < 0)
                return {};
            place_sws_ = sws_getCachedContext(place_sws_, cw_, ch_, AV_PIX_FMT_YUVA420P, cw_, ch_, AV_PIX_FMT_RGBA,
                                              SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!place_sws_)
                return {};
            sws_scale(place_sws_, yuva->data, yuva->linesize, 0, ch_, over->data, over->linesize);
            if (under->format != AV_PIX_FMT_RGBA)
                under = conform(under.get(), cw_, ch_, AV_PIX_FMT_RGBA);
            if (av_frame_make_writable(under.get()) < 0)
                return {};
            for (int y = 0; y < ch_; ++y) {
                std::uint8_t *d = under->data[0] + std::ptrdiff_t(y) * under->linesize[0];
                const std::uint8_t *s = over->data[0] + std::ptrdiff_t(y) * over->linesize[0];
                for (int x = 0; x < cw_; ++x) {
                    const int a = s[4 * x + 3];
                    if (a >= 255) {
                        d[4 * x + 0] = s[4 * x + 0];
                        d[4 * x + 1] = s[4 * x + 1];
                        d[4 * x + 2] = s[4 * x + 2];
                    } else if (a > 0) {
                        d[4 * x + 0] = std::uint8_t((s[4 * x + 0] * a + d[4 * x + 0] * (255 - a) + 127) / 255);
                        d[4 * x + 1] = std::uint8_t((s[4 * x + 1] * a + d[4 * x + 1] * (255 - a) + 127) / 255);
                        d[4 * x + 2] = std::uint8_t((s[4 * x + 2] * a + d[4 * x + 2] * (255 - a) + 127) / 255);
                    }
                    d[4 * x + 3] = 255;
                }
            }
        } else {
            for (int y = 0; y < ch_; ++y) {
                std::uint8_t *dy = under->data[0] + std::ptrdiff_t(y) * under->linesize[0];
                const std::uint8_t *sy = yuva->data[0] + std::ptrdiff_t(y) * yuva->linesize[0];
                const std::uint8_t *sa = yuva->data[3] + std::ptrdiff_t(y) * yuva->linesize[3];
                for (int x = 0; x < cw_; ++x) {
                    const int a = sa[x];
                    dy[x] = std::uint8_t((sy[x] * a + dy[x] * (255 - a) + 127) / 255);
                }
            }
            const int cw2 = (cw_ + 1) / 2, ch2 = (ch_ + 1) / 2;
            for (int y = 0; y < ch2; ++y) {
                for (int p = 1; p <= 2; ++p) {
                    std::uint8_t *d = under->data[p] + std::ptrdiff_t(y) * under->linesize[p];
                    const std::uint8_t *s = yuva->data[p] + std::ptrdiff_t(y) * yuva->linesize[p];
                    for (int x = 0; x < cw2; ++x) {
                        const int a = yuva->data[3][std::ptrdiff_t(std::min(ch_ - 1, y * 2)) * yuva->linesize[3] +
                                                   std::min(cw_ - 1, x * 2)];
                        d[x] = std::uint8_t((s[x] * a + d[x] * (255 - a) + 127) / 255);
                    }
                }
            }
        }
        under->pts = t;
        ++fast_frames_;
        return under;
    } catch (...) {
        return {};
    }
}

std::size_t Compositor::max_prepared() const {
    if (const char *env = std::getenv("LVE_PREROLL_PREPARED"))
        return std::size_t(std::max(1, std::atoi(env)));
    return std::size_t(SharedFrameCache::preroll_prepared_limit());
}

void Compositor::update_spans() {
    if (spans_valid_ && spans_rev_ == project_.revision())
        return;
    spans_.clear();
    const Micros frame = project_.frame_time(1);
    for (const auto &tr : project_.tracks)
        for (std::size_t i = 0; i < tr.clips.size(); ++i) {
            const Clip &c = tr.clips[i];
            Span s;
            s.start = c.start;
            s.end = c.end();
            s.lead = project_.transition_lead(c);
            // A clip that fades out under the next one plays past its end.
            for (const auto &k : tr.clips)
                if (k.start >= s.end - frame && k.transition > 0 && std::llabs(k.start - s.end) <= frame)
                    s.tail = k.transition;
            spans_[c.id] = s;
        }
    spans_rev_ = project_.revision();
    spans_valid_ = true;
}

void Compositor::evict(Micros t) {
    update_spans();
    const Micros w = opt_.keep_window;
    for (auto it = sources_.begin(); it != sources_.end();) {
        auto s = spans_.find(it->first);
        if (s != spans_.end() && s->second.start - w - s->second.lead <= t && t <= s->second.end + w + s->second.tail)
            ++it;
        else
            it = sources_.erase(it);
    }
    auto near = [&](int id) {
        auto s = spans_.find(id);
        return s != spans_.end() && s->second.start - w <= t && t <= s->second.end + w;
    };
    {
        std::lock_guard<std::mutex> lock(prep_mutex_);
        for (auto it = prepared_.begin(); it != prepared_.end();)
            it = near(it->first) ? std::next(it) : prepared_.erase(it);
    }
    for (auto it = stills_.begin(); it != stills_.end();)
        it = near(it->first) ? std::next(it) : stills_.erase(it);
}

}  // namespace lve
