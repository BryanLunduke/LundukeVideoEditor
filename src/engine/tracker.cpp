// SPDX-License-Identifier: GPL-3.0-or-later

#include "tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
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

Gray to_gray(const AVFrame *f) {
    Gray g;
    if (!f || f->width <= 0 || f->height <= 0)
        return g;
    g.w = f->width;
    g.h = f->height;
    g.p.resize(std::size_t(g.w) * g.h);
    SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), g.w, g.h, AV_PIX_FMT_GRAY8,
                                     SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws)
        return g;
    std::uint8_t *dst[4] = {g.p.data(), nullptr, nullptr, nullptr};
    int stride[4] = {g.w, 0, 0, 0};
    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, stride);
    sws_freeContext(sws);
    return g;
}

double sad(const Gray &img, const Gray &tmpl, int x, int y) {
    double s = 0;
    for (int j = 0; j < tmpl.h; ++j)
        for (int i = 0; i < tmpl.w; ++i)
            s += std::abs(int(img.at(x + i, y + j)) - int(tmpl.at(i, j)));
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
    double best_s = 1e300;
    const int x0 = std::max(0, prev.x - radius);
    const int y0 = std::max(0, prev.y - radius);
    const int x1 = std::min(img.w - tmpl.w, prev.x + radius);
    const int y1 = std::min(img.h - tmpl.h, prev.y + radius);
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const double s = sad(img, tmpl, x, y);
            if (s < best_s) {
                best_s = s;
                best.x = x;
                best.y = y;
            }
        }
    }
    best.w = tmpl.w;
    best.h = tmpl.h;
    return best;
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
        for (int n = 0; n < frames; n += step) {
            if ((stop && stop->load()) || (progress && !progress(double(n) / frames))) {
                r.cancelled = true;
                r.error = "cancelled";
                return r;
            }
            const Micros src_t = req.clip_in + Micros(std::llround(double(n) / fps * kSecond));
            const AVFrame *f = src.frame_at(src_t);
            Gray g = to_gray(f);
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
                prev = match(g, templ, prev, radius);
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
