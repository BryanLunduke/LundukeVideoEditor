// SPDX-License-Identifier: GPL-3.0-or-later
// Fix 6: the optical-flow render cut into stretches rendered side by side
// gives the same frames (same count, same times, near-identical pictures)
// as one long render, and is faster.

#include "../src/engine/conform.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace lve;

namespace {

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// PSNR of the luma planes (10-bit).
double psnr(const AVFrame *a, const AVFrame *b) {
    double se = 0;
    long long n = 0;
    for (int y = 0; y < a->height; ++y) {
        const auto *ra = reinterpret_cast<const std::uint16_t *>(a->data[0] + std::ptrdiff_t(y) * a->linesize[0]);
        const auto *rb = reinterpret_cast<const std::uint16_t *>(b->data[0] + std::ptrdiff_t(y) * b->linesize[0]);
        for (int x = 0; x < a->width; ++x, ++n) {
            const double d = double(ra[x]) - double(rb[x]);
            se += d * d;
        }
    }
    const double mse = se / double(std::max(1LL, n));
    return mse <= 0 ? 99.0 : 10 * std::log10(1023.0 * 1023.0 / mse);
}

}  // namespace

int main() {
    const std::string dir = tu::make_tmp("lve-flow-XXXXXX");
    g_setenv("XDG_CACHE_HOME", (dir + "/cache").c_str(), TRUE);
    const int W = 320, H = 180, N = 72;  // 3 s at 24 fps
    const std::string src = dir + "/pan.mkv";
    tu::write_video(src, W, H, AV_PIX_FMT_YUV420P, {}, N, [&](AVFrame *f, int i) {
        for (int y = 0; y < H; ++y) {
            std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
            for (int x = 0; x < W; ++x) {
                const int u = x - 3 * i;
                row[x] = std::uint8_t(40 + ((u * 7 + y * 3) & 63) + (((u >> 4) ^ (y >> 4)) & 1) * 60);
            }
        }
        const int sx = 20 + 4 * i, sy = 20 + i;
        for (int y = sy; y < sy + 40 && y < H; ++y)
            for (int x = sx; x < sx + 40 && x < W; ++x)
                f->data[0][std::ptrdiff_t(y) * f->linesize[0] + x] = 235;
        for (int p = 1; p < 3; ++p)
            for (int y = 0; y < H / 2; ++y)
                std::memset(f->data[p] + std::ptrdiff_t(y) * f->linesize[p], 128, W / 2);
    }, "ffv1", {24, 1});

    Clip c;
    c.path = src;
    c.out = 3 * kSecond;
    c.interp.motion = 2;
    const ConformPlan pl = conform_plan(c, 0, 24, 30);
    CHECK(!pl.cache.empty());
    std::string err;

    auto t0 = std::chrono::steady_clock::now();
    CHECK(render_conform_cache(src, pl, nullptr, nullptr, &err, 1));
    const double one = seconds_since(t0);
    const std::string serial = dir + "/serial.mov";
    CHECK(g_rename(pl.cache.c_str(), serial.c_str()) == 0);

    double last = -1;
    t0 = std::chrono::steady_clock::now();
    CHECK(render_conform_cache(src, pl, [&](double v) { last = v; }, nullptr, &err, 4));
    const double four = seconds_since(t0);
    std::printf("optical flow %dx%d, %d frames: 1 thread %.2f s, 4 stretches %.2f s (%.2fx); progress %.2f\n", W, H, N,
                one, four, one / std::max(1e-6, four), last);
    CHECK(last == 1.0);
    CHECK(g_file_test(pl.cache.c_str(), G_FILE_TEST_EXISTS));
    // No parts left behind.
    for (int i = 0; i < 4; ++i)
        CHECK(!g_file_test((pl.cache + ".part" + std::to_string(i) + ".mov").c_str(), G_FILE_TEST_EXISTS));
    CHECK(!g_file_test((pl.cache + ".partial.mov").c_str(), G_FILE_TEST_EXISTS));

    // Frame for frame: same count, times and (near enough) pictures.
    {
        VideoSource a(serial), b(pl.cache);
        CHECK(std::fabs(av_q2d(b.frame_rate()) - 30) < 0.01);
        CHECK(b.pix_fmt() == AV_PIX_FMT_YUV422P10LE);
        std::vector<FramePtr> fa, fb;
        std::vector<Micros> ta, tb;
        for (const AVFrame *f = a.frame_at(0); f; f = a.next_frame()) {
            fa.push_back(ref_frame(f));
            ta.push_back(a.pts());
        }
        for (const AVFrame *f = b.frame_at(0); f; f = b.next_frame()) {
            fb.push_back(ref_frame(f));
            tb.push_back(b.pts());
        }
        std::printf("frames: serial %zu, stretches %zu\n", fa.size(), fb.size());
        CHECK(fa.size() == fb.size() && fa.size() >= 85);
        CHECK(ta == tb);
        double worst = 99;
        std::size_t at = 0;
        for (std::size_t i = 0; i < std::min(fa.size(), fb.size()); ++i) {
            const double p = psnr(fa[i].get(), fb[i].get());
            if (p < worst) {
                worst = p;
                at = i;
            }
        }
        std::printf("worst frame PSNR vs one render: %.1f dB (frame %zu)\n", worst, at);
        CHECK(worst >= 35.0);
    }
    // Cancelled: nothing left.
    g_unlink(pl.cache.c_str());
    std::atomic<bool> stop{true};
    CHECK(!render_conform_cache(src, pl, nullptr, &stop, &err, 4) && err == "cancelled");
    CHECK(!g_file_test(pl.cache.c_str(), G_FILE_TEST_EXISTS));
    for (int i = 0; i < 4; ++i)
        CHECK(!g_file_test((pl.cache + ".part" + std::to_string(i) + ".mov").c_str(), G_FILE_TEST_EXISTS));
    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
