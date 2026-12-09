// SPDX-License-Identifier: GPL-3.0-or-later

#include "scopes.hpp"

#include <algorithm>
#include <cmath>

namespace lve {

int luma709(int r, int g, int b) { return std::clamp(int(std::lround(0.2126 * r + 0.7152 * g + 0.0722 * b)), 0, 255); }

void chroma709(int r, int g, int b, double &cb, double &cr) {
    const double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    cb = (b - y) / 1.8556;
    cr = (r - y) / 1.5748;
}

namespace {

// Sampling step so at most ~1 M pixels are visited.
int step_for(const AVFrame *f) {
    const double px = double(f->width) * f->height;
    return px <= 1.1e6 ? 1 : int(std::ceil(std::sqrt(px / 1.0e6)));
}

std::uint32_t argb(double a, double r, double g, double b) {
    a = std::clamp(a, 0.0, 1.0);
    auto c = [&](double v) { return std::uint32_t(std::lround(std::clamp(v, 0.0, 1.0) * a * 255)); };
    return (std::uint32_t(std::lround(a * 255)) << 24) | (c(r) << 16) | (c(g) << 8) | c(b);
}

// Accumulated hits -> a glow: log scale against the busiest bin.
void tone(const std::vector<std::uint32_t> &hits, std::uint32_t peak, double r, double g, double b,
          std::vector<double> &rgb_out, int channel_mask) {
    const double lp = std::log1p(double(std::max<std::uint32_t>(peak, 1)));
    for (std::size_t i = 0; i < hits.size(); ++i) {
        if (!hits[i])
            continue;
        const double v = 0.25 + 0.75 * std::log1p(double(hits[i])) / lp;
        if (channel_mask & 1)
            rgb_out[3 * i] += v * r;
        if (channel_mask & 2)
            rgb_out[3 * i + 1] += v * g;
        if (channel_mask & 4)
            rgb_out[3 * i + 2] += v * b;
    }
}

}  // namespace

void histogram(const AVFrame *f, Histogram &out) {
    for (auto &h : out)
        h.fill(0);
    if (!f || f->format != AV_PIX_FMT_RGBA)
        return;
    const int st = step_for(f);
    for (int y = 0; y < f->height; y += st) {
        const std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
        for (int x = 0; x < f->width; x += st) {
            const std::uint8_t *p = row + 4 * x;
            ++out[0][p[0]];
            ++out[1][p[1]];
            ++out[2][p[2]];
            ++out[3][std::size_t(luma709(p[0], p[1], p[2]))];
        }
    }
}

void render_scope(const AVFrame *f, ScopeKind kind, int w, int h, ScopeImage &out) {
    out.width = w;
    out.height = h;
    out.pixels.assign(std::size_t(w) * h, 0);
    if (!f || f->format != AV_PIX_FMT_RGBA || w < 8 || h < 8)
        return;
    const int st = step_for(f);
    std::vector<double> rgb(std::size_t(w) * h * 3, 0.0);
    auto put = [&](std::vector<std::uint32_t> &hits, int x, int y) {
        if (x >= 0 && x < w && y >= 0 && y < h)
            ++hits[std::size_t(y) * w + x];
    };
    if (kind == ScopeKind::Waveform || kind == ScopeKind::Parade) {
        const bool parade = kind == ScopeKind::Parade;
        const int planes = parade ? 3 : 1;
        std::vector<std::vector<std::uint32_t>> hits(std::size_t(planes), std::vector<std::uint32_t>(std::size_t(w) * h, 0));
        const int pw = parade ? w / 3 : w;
        for (int y = 0; y < f->height; y += st) {
            const std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
            for (int x = 0; x < f->width; x += st) {
                const std::uint8_t *p = row + 4 * x;
                const int sx = x * pw / f->width;
                if (parade) {
                    for (int c = 0; c < 3; ++c)
                        put(hits[std::size_t(c)], c * pw + sx, (h - 1) - p[c] * (h - 1) / 255);
                } else {
                    put(hits[0], sx, (h - 1) - luma709(p[0], p[1], p[2]) * (h - 1) / 255);
                }
            }
        }
        for (int c = 0; c < planes; ++c) {
            const std::uint32_t peak = *std::max_element(hits[std::size_t(c)].begin(), hits[std::size_t(c)].end());
            if (!parade)
                tone(hits[0], peak, 0.55, 0.95, 0.65, rgb, 7);
            else
                tone(hits[std::size_t(c)], peak, c == 0 ? 1.0 : 0.25, c == 1 ? 1.0 : 0.25, c == 2 ? 1.0 : 0.35, rgb, 7);
        }
    } else if (kind == ScopeKind::Vectorscope) {
        std::vector<std::uint32_t> hits(std::size_t(w) * h, 0);
        const int side = std::min(w, h);
        const double cx = (w - 1) / 2.0, cy = (h - 1) / 2.0, scale = (side / 2.0 - 4) / 128.0;
        std::vector<double> colr(std::size_t(w) * h * 3, 0.0);
        for (int y = 0; y < f->height; y += st) {
            const std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
            for (int x = 0; x < f->width; x += st) {
                const std::uint8_t *p = row + 4 * x;
                double cb, cr;
                chroma709(p[0], p[1], p[2], cb, cr);
                const int vx = int(std::lround(cx + cb * scale)), vy = int(std::lround(cy - cr * scale));
                if (vx < 0 || vx >= w || vy < 0 || vy >= h)
                    continue;
                const std::size_t i = std::size_t(vy) * w + vx;
                ++hits[i];
                colr[3 * i] += p[0];
                colr[3 * i + 1] += p[1];
                colr[3 * i + 2] += p[2];
            }
        }
        const std::uint32_t peak = *std::max_element(hits.begin(), hits.end());
        const double lp = std::log1p(double(std::max<std::uint32_t>(peak, 1)));
        for (std::size_t i = 0; i < hits.size(); ++i) {
            if (!hits[i])
                continue;
            const double v = 0.35 + 0.65 * std::log1p(double(hits[i])) / lp;
            // Tinted by the average colour that landed there, brightened.
            for (int c = 0; c < 3; ++c)
                rgb[3 * i + std::size_t(c)] = v * (0.45 + 0.55 * colr[3 * i + std::size_t(c)] / hits[i] / 255.0);
        }
    } else {  // Histogram
        Histogram hg;
        histogram(f, hg);
        std::uint32_t peak = 1;
        for (int c = 0; c < 4; ++c)
            for (int i = 1; i < 255; ++i)  // ignore clipped ends for scaling
                peak = std::max(peak, hg[std::size_t(c)][std::size_t(i)]);
        for (int c = 0; c < 3; ++c) {
            for (int x = 0; x < w; ++x) {
                const int bin = x * 256 / w;
                const double v = std::min(1.0, double(hg[std::size_t(c)][std::size_t(bin)]) / peak);
                const int top = h - 1 - int(v * (h - 2));
                for (int y = top; y < h; ++y)
                    rgb[3 * (std::size_t(y) * w + x) + std::size_t(c)] += 0.6;
            }
        }
    }
    for (std::size_t i = 0; i < out.pixels.size(); ++i) {
        const double r = rgb[3 * i], g = rgb[3 * i + 1], b = rgb[3 * i + 2];
        const double m = std::max({r, g, b});
        if (m > 0)
            out.pixels[i] = argb(std::min(1.0, m * 1.2), r / m, g / m, b / m);
    }
}

bool false_colour_of(int y, int &r, int &g, int &b) {
    const double ire = y * 100.0 / 255.0;
    struct Band {
        double lo, hi;
        int r, g, b;
    };
    static const Band bands[] = {
        {-1, 2.5, 120, 40, 160},    // crushed: purple
        {2.5, 10, 30, 70, 220},     // near black: blue
        {10, 20, 40, 150, 160},     // shadows: teal
        {38, 42, 70, 200, 70},      // 18% grey: green
        {52, 56, 235, 140, 170},    // skin (one stop over grey): pink
        {93, 99, 240, 220, 40},     // near white: yellow
        {99, 101, 230, 40, 40},     // clipped: red
    };
    for (const Band &bd : bands)
        if (ire >= bd.lo && ire < bd.hi) {
            r = bd.r;
            g = bd.g;
            b = bd.b;
            return true;
        }
    return false;
}

void apply_false_colour(AVFrame *f) {
    if (!f || f->format != AV_PIX_FMT_RGBA)
        return;
    for (int y = 0; y < f->height; ++y) {
        std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
        for (int x = 0; x < f->width; ++x) {
            std::uint8_t *p = row + 4 * x;
            const int l = luma709(p[0], p[1], p[2]);
            int r, g, b;
            if (false_colour_of(l, r, g, b)) {
                p[0] = std::uint8_t(r);
                p[1] = std::uint8_t(g);
                p[2] = std::uint8_t(b);
            } else {
                // Everything else as a dim grey of its own level.
                const std::uint8_t v = std::uint8_t(l * 3 / 4 + 16);
                p[0] = p[1] = p[2] = v;
            }
        }
    }
}

void apply_zebra(AVFrame *f, double level_ire, int phase) {
    if (!f || f->format != AV_PIX_FMT_RGBA)
        return;
    const int thr = std::clamp(int(std::lround(level_ire * 255.0 / 100.0)), 0, 255);
    const int period = std::max(6, f->width / 120);
    for (int y = 0; y < f->height; ++y) {
        std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
        for (int x = 0; x < f->width; ++x) {
            std::uint8_t *p = row + 4 * x;
            if (luma709(p[0], p[1], p[2]) < thr)
                continue;
            if (((x + y + phase) / (period / 2)) % 2 == 0)
                p[0] = p[1] = p[2] = 30;
        }
    }
}

}  // namespace lve
