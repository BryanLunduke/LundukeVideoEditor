// SPDX-License-Identifier: GPL-3.0-or-later
// PW3: scopes and exposure overlays on known pictures.

#include "../src/engine/scopes.hpp"
#include "check.hpp"

#include <cmath>

using namespace lve;

namespace {

FramePtr rgba(int w, int h) {
    FramePtr f = make_frame();
    f->width = w;
    f->height = h;
    f->format = AV_PIX_FMT_RGBA;
    av_frame_get_buffer(f.get(), 0);
    return f;
}

void fill(AVFrame *f, int x0, int x1, int r, int g, int b) {
    for (int y = 0; y < f->height; ++y)
        for (int x = x0; x < x1; ++x) {
            std::uint8_t *p = f->data[0] + std::ptrdiff_t(y) * f->linesize[0] + 4 * x;
            p[0] = std::uint8_t(r);
            p[1] = std::uint8_t(g);
            p[2] = std::uint8_t(b);
            p[3] = 255;
        }
}

bool lit(const ScopeImage &s, int x, int y) { return (s.pixels[std::size_t(y) * s.width + x] >> 24) != 0; }

}  // namespace

int main() {
    // Luma maths: white 255, black 0, pure green 0.7152.
    CHECK(luma709(255, 255, 255) == 255 && luma709(0, 0, 0) == 0);
    CHECK(luma709(0, 255, 0) == 182);
    double cb, cr;
    chroma709(128, 128, 128, cb, cr);
    CHECK(std::fabs(cb) < 1e-9 && std::fabs(cr) < 1e-9);
    chroma709(255, 0, 0, cb, cr);
    CHECK(cr > 120 && cb < 0);

    // Left half black, right half white.
    FramePtr f = rgba(640, 360);
    fill(f.get(), 0, 320, 0, 0, 0);
    fill(f.get(), 320, 640, 255, 255, 255);

    // Histogram: half the samples at 0, half at 255, nothing between.
    Histogram hg;
    histogram(f.get(), hg);
    CHECK(hg[3][0] == hg[3][255] && hg[3][0] == 640u * 360u / 2);
    std::uint32_t mid = 0;
    for (int i = 1; i < 255; ++i)
        mid += hg[3][std::size_t(i)];
    CHECK(mid == 0);

    // Waveform: black on the left at the bottom, white on the right at the top.
    ScopeImage s;
    render_scope(f.get(), ScopeKind::Waveform, 256, 128, s);
    CHECK(lit(s, 10, 127) && !lit(s, 10, 0));
    CHECK(lit(s, 200, 0) && !lit(s, 200, 127));
    CHECK(!lit(s, 10, 64) && !lit(s, 200, 64));

    // Parade: a red picture lights R at the top, G and B at the bottom.
    FramePtr red = rgba(320, 180);
    fill(red.get(), 0, 320, 255, 0, 0);
    render_scope(red.get(), ScopeKind::Parade, 300, 100, s);
    CHECK(lit(s, 50, 0) && !lit(s, 50, 99));
    CHECK(lit(s, 150, 99) && !lit(s, 150, 0));
    CHECK(lit(s, 250, 99) && !lit(s, 250, 0));

    // Vectorscope: grey at the centre; red up and to the left (Cr up, Cb < 0).
    FramePtr grey = rgba(64, 64);
    fill(grey.get(), 0, 64, 128, 128, 128);
    render_scope(grey.get(), ScopeKind::Vectorscope, 101, 101, s);
    CHECK(lit(s, 50, 50));
    int lit_count = 0;
    for (auto px : s.pixels)
        lit_count += (px >> 24) != 0;
    CHECK(lit_count == 1);
    render_scope(red.get(), ScopeKind::Vectorscope, 101, 101, s);
    bool found = false;
    for (int y = 0; y < 40; ++y)
        for (int x = 0; x < 50; ++x)
            found = found || lit(s, x, y);
    CHECK(found && !lit(s, 50, 50));

    // Histogram picture is drawn.
    render_scope(f.get(), ScopeKind::Histogram, 256, 100, s);
    CHECK(lit(s, 0, 99) && lit(s, 255, 99));

    // Big frames are sampled but give the same shape.
    FramePtr big = rgba(3840, 2160);
    fill(big.get(), 0, 1920, 0, 0, 0);
    fill(big.get(), 1920, 3840, 255, 255, 255);
    render_scope(big.get(), ScopeKind::Waveform, 256, 128, s);
    CHECK(lit(s, 10, 127) && lit(s, 200, 0) && !lit(s, 10, 64));

    // Zebras at 95 IRE: stripes on the white, none on the black.
    FramePtr z = rgba(640, 360);
    fill(z.get(), 0, 320, 40, 40, 40);
    fill(z.get(), 320, 640, 250, 250, 250);
    apply_zebra(z.get(), 95);
    int striped_white = 0, striped_dark = 0;
    for (int x = 0; x < 640; ++x) {
        const std::uint8_t *p = z->data[0] + std::ptrdiff_t(100) * z->linesize[0] + 4 * x;
        if (p[0] == 30)
            (x < 320 ? striped_dark : striped_white)++;
    }
    CHECK(striped_dark == 0 && striped_white > 100 && striped_white < 220);

    // False colour: clipped white is red, black is purple, 18% grey green.
    FramePtr fc = rgba(30, 10);
    fill(fc.get(), 0, 10, 255, 255, 255);
    fill(fc.get(), 10, 20, 0, 0, 0);
    fill(fc.get(), 20, 30, 102, 102, 102);  // 40 IRE
    apply_false_colour(fc.get());
    const std::uint8_t *row = fc->data[0] + std::ptrdiff_t(5) * fc->linesize[0];
    CHECK(row[4 * 5] == 230 && row[4 * 5 + 1] == 40);
    CHECK(row[4 * 15] == 120 && row[4 * 15 + 2] == 160);
    CHECK(row[4 * 25] == 70 && row[4 * 25 + 1] == 200);

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
