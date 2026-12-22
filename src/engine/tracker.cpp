// SPDX-License-Identifier: GPL-3.0-or-later

#include "tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace lve {

namespace {

struct Gray {
    int w = 0, h = 0;
    std::vector<std::uint8_t> p;
    std::uint8_t at(int x, int y) const {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return p[std::size_t(y) * w + x];
    }
};

struct GrayScaler {
    SwsContext *sws = nullptr;
    ~GrayScaler() { sws_freeContext(sws); }
    GrayScaler() = default;
    GrayScaler(const GrayScaler &) = delete;
    GrayScaler &operator=(const GrayScaler &) = delete;

    Gray convert(const AVFrame *f, int dw, int dh) {
        Gray g;
        if (!f || f->width <= 0 || f->height <= 0 || dw <= 0 || dh <= 0)
            return g;
        g.w = dw;
        g.h = dh;
        g.p.resize(std::size_t(g.w) * g.h);
        sws = sws_getCachedContext(sws, f->width, f->height, AVPixelFormat(f->format), dw, dh, AV_PIX_FMT_GRAY8,
                                   SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws)
            return {};
        std::uint8_t *dst[4] = {g.p.data(), nullptr, nullptr, nullptr};
        int stride[4] = {g.w, 0, 0, 0};
        sws_scale(sws, f->data, f->linesize, 0, f->height, dst, stride);
        return g;
    }
};

Gray shrink(const Gray &img, int factor) {
    Gray o;
    if (factor <= 1 || img.w < factor || img.h < factor)
        return img;
    o.w = std::max(1, img.w / factor);
    o.h = std::max(1, img.h / factor);
    o.p.resize(std::size_t(o.w) * o.h);
    for (int y = 0; y < o.h; ++y) {
        for (int x = 0; x < o.w; ++x) {
            int s = 0, n = 0;
            for (int j = 0; j < factor; ++j) {
                const int sy = y * factor + j;
                if (sy >= img.h)
                    break;
                for (int i = 0; i < factor; ++i) {
                    const int sx = x * factor + i;
                    if (sx >= img.w)
                        break;
                    s += img.p[std::size_t(sy) * img.w + sx];
                    ++n;
                }
            }
            o.p[std::size_t(y) * o.w + x] = std::uint8_t(n ? s / n : 0);
        }
    }
    return o;
}

int sad_at(const Gray &img, const Gray &tmpl, int x, int y) {
    int s = 0;
    for (int j = 0; j < tmpl.h; ++j) {
        const int iy = std::clamp(y + j, 0, img.h - 1);
        const std::uint8_t *ir = img.p.data() + std::size_t(iy) * img.w;
        const std::uint8_t *tr = tmpl.p.data() + std::size_t(j) * tmpl.w;
        int i = 0;
        for (; i + 4 <= tmpl.w; i += 4) {
            s += std::abs(int(ir[std::clamp(x + i, 0, img.w - 1)]) - int(tr[i]));
            s += std::abs(int(ir[std::clamp(x + i + 1, 0, img.w - 1)]) - int(tr[i + 1]));
            s += std::abs(int(ir[std::clamp(x + i + 2, 0, img.w - 1)]) - int(tr[i + 2]));
            s += std::abs(int(ir[std::clamp(x + i + 3, 0, img.w - 1)]) - int(tr[i + 3]));
        }
        for (; i < tmpl.w; ++i)
            s += std::abs(int(ir[std::clamp(x + i, 0, img.w - 1)]) - int(tr[i]));
    }
    return s;
}

Gray crop(const Gray &img, TrackBox b) {
    Gray t;
    b.x = std::clamp(b.x, 0, std::max(0, img.w - 1));
    b.y = std::clamp(b.y, 0, std::max(0, img.h - 1));
    b.w = std::clamp(b.w, 4, img.w - b.x);
    b.h = std::clamp(b.h, 4, img.h - b.y);
    t.w = b.w;
    t.h = b.h;
    t.p.resize(std::size_t(t.w) * t.h);
    for (int y = 0; y < t.h; ++y)
        for (int x = 0; x < t.w; ++x)
            t.p[std::size_t(y) * t.w + x] = img.at(b.x + x, b.y + y);
    return t;
}

TrackBox match(const Gray &img, const Gray &tmpl, TrackBox prev, int radius) {
    TrackBox best = prev;
    best.w = tmpl.w;
    best.h = tmpl.h;
    const int x0 = std::max(0, prev.x - radius);
    const int y0 = std::max(0, prev.y - radius);
    const int x1 = std::min(img.w - tmpl.w, prev.x + radius);
    const int y1 = std::min(img.h - tmpl.h, prev.y + radius);
    if (x1 < x0 || y1 < y0)
        return best;
    const int rows = y1 - y0 + 1;
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const int workers = int(std::clamp(hw, 1u, 8u));
    if (workers <= 1 || rows < 8) {
        int best_s = 0x7fffffff;
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const int s = sad_at(img, tmpl, x, y);
                if (s < best_s) {
                    best_s = s;
                    best.x = x;
                    best.y = y;
                }
            }
        }
        return best;
    }
    std::mutex mu;
    int best_s = 0x7fffffff;
    std::vector<std::thread> pool;
    pool.reserve(std::size_t(workers));
    for (int w = 0; w < workers; ++w) {
        pool.emplace_back([&, w] {
            int local_s = 0x7fffffff, local_x = prev.x, local_y = prev.y;
            for (int y = y0 + w; y <= y1; y += workers) {
                for (int x = x0; x <= x1; ++x) {
                    const int s = sad_at(img, tmpl, x, y);
                    if (s < local_s) {
                        local_s = s;
                        local_x = x;
                        local_y = y;
                    }
                }
            }
            std::lock_guard<std::mutex> lock(mu);
            if (local_s < best_s) {
                best_s = local_s;
                best.x = local_x;
                best.y = local_y;
            }
        });
    }
    for (auto &th : pool)
        th.join();
    return best;
}

TrackBox match_pyramid(const Gray &img, const Gray &tmpl, TrackBox prev, int radius) {
    const int factor = (img.w >= 160 && img.h >= 90 && tmpl.w >= 8 && tmpl.h >= 8) ? 4 : 2;
    if (img.w < 32 || img.h < 32 || tmpl.w < 8) {
        return match(img, tmpl, prev, radius);
    }
    const Gray cimg = shrink(img, factor);
    const Gray ctmpl = shrink(tmpl, factor);
    if (ctmpl.w < 2 || ctmpl.h < 2)
        return match(img, tmpl, prev, radius);
    TrackBox cprev = prev;
    cprev.x = prev.x / factor;
    cprev.y = prev.y / factor;
    cprev.w = ctmpl.w;
    cprev.h = ctmpl.h;
    const int cr = std::max(2, (radius + factor - 1) / factor);
    TrackBox coarse = match(cimg, ctmpl, cprev, cr);
    TrackBox mid = prev;
    mid.x = coarse.x * factor;
    mid.y = coarse.y * factor;
    mid.w = tmpl.w;
    mid.h = tmpl.h;
    const int refine = std::max(factor + 1, 4);
    return match(img, tmpl, mid, refine);
}

}  // namespace

TrackResult track_region(const TrackRequest &req, const std::function<bool(double)> &progress, std::atomic<bool> *stop) {
    TrackResult r;
    try {
        if (req.path.empty()) {
            r.error = "no media to track";
            return r;
        }
        VideoSource src(req.path);
        const int sw = req.source_w > 0 ? req.source_w : src.width();
        const int sh = req.source_h > 0 ? req.source_h : src.height();
        TrackBox box = req.box;
        box.w = std::max(4, box.w);
        box.h = std::max(4, box.h);
        const double fps = req.fps > 1 ? req.fps : 30;
        const int step = std::max(1, req.step_frames);
        const Micros span = std::max<Micros>(1, req.clip_out - req.clip_in);
        const int frames = std::max(1, int(std::llround(double(span) / kSecond * fps)));
        Gray templ;
        TrackBox prev = box;
        const int radius = std::max(12, std::max(box.w, box.h));
        GrayScaler scaler;
        for (int n = 0; n < frames; n += step) {
            if ((stop && stop->load()) || (progress && !progress(double(n) / frames))) {
                r.cancelled = true;
                r.error = "cancelled";
                return r;
            }
            const Micros src_t = req.clip_in + Micros(std::llround(double(n) / fps * kSecond));
            const AVFrame *f = src.frame_at(src_t);
            Gray g = scaler.convert(f, f ? f->width : 0, f ? f->height : 0);
            if (g.w <= 0) {
                r.error = "could not decode a frame";
                return r;
            }
            if (n == 0) {
                templ = crop(g, box);
                prev = box;
                prev.w = templ.w;
                prev.h = templ.h;
            } else {
                prev = match_pyramid(g, templ, prev, radius);
            }
            TrackSample s;
            const Micros local = Micros(std::llround(double(n) / fps * kSecond / std::max(0.01, req.speed)));
            s.t = req.clip_start + local;
            const double cx = prev.x + prev.w / 2.0;
            const double cy = prev.y + prev.h / 2.0;
            s.x = cx * double(req.project_w) / std::max(1, sw);
            s.y = cy * double(req.project_h) / std::max(1, sh);
            r.samples.push_back(s);
        }
        if (progress)
            progress(1);
        r.ok = !r.samples.empty();
        if (!r.ok)
            r.error = "nothing to track";
    } catch (const std::exception &e) {
        r.error = e.what();
    }
    return r;
}

void bake_track_keys(Clip &overlay, const std::vector<TrackSample> &samples) {
    if (samples.empty())
        return;
    const Micros t0 = samples.front().t;
    const Micros t1 = samples.back().t;
    const Micros tol = 1000;
    auto prune_range = [&](const std::string &prop) {
        auto it = overlay.keys.find(prop);
        if (it == overlay.keys.end())
            return;
        auto &k = it->second;
        k.erase(std::remove_if(k.begin(), k.end(),
                               [&](const Key &key) {
                                   const Micros tl = overlay.key_to_timeline(key.t);
                                   return tl + tol >= t0 && tl - tol <= t1;
                               }),
                k.end());
        if (k.empty())
            overlay.keys.erase(it);
    };
    prune_range("x");
    prune_range("y");
    const double x0 = samples.front().x;
    const double y0 = samples.front().y;
    for (const TrackSample &s : samples) {
        overlay.set_key("x", s.t, s.x - x0, tol);
        overlay.set_key("y", s.t, s.y - y0, tol);
    }
}

}  // namespace lve
