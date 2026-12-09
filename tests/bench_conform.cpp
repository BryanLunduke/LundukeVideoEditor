// SPDX-License-Identifier: GPL-3.0-or-later
// Fix 6 bench: time the optical-flow conform render of a generated 1080p
// 24 fps clip to 30 fps. bench_conform DIR SECONDS [THREADS]
// Set XDG_CACHE_HOME to a scratch directory: the render goes in its cache.

#include "../src/engine/conform.hpp"
#include "film_util.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace lve;

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: bench_conform DIR SECONDS [THREADS]\n");
        return 2;
    }
    const std::string dir = argv[1];
    const int secs = std::atoi(argv[2]);
    const int threads = argc > 3 ? std::atoi(argv[3]) : 0;
    const int W = 1920, H = 1080, n = secs * 24;
    const std::string src = dir + "/flow-src-" + std::to_string(secs) + ".mkv";
    if (!g_file_test(src.c_str(), G_FILE_TEST_EXISTS)) {
        // A textured background panning right and a bright square moving
        // down-right: real motion for the estimator.
        tu::write_video(src, W, H, AV_PIX_FMT_YUV420P, {}, n, [&](AVFrame *f, int i) {
            for (int y = 0; y < H; ++y) {
                std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
                for (int x = 0; x < W; ++x) {
                    const int u = x - 6 * i;
                    row[x] = std::uint8_t(40 + ((u * 7 + y * 3) & 63) + (((u >> 5) ^ (y >> 5)) & 1) * 60);
                }
            }
            const int sx = 200 + 14 * i, sy = 150 + 5 * i;
            for (int y = sy; y < sy + 160 && y < H; ++y)
                for (int x = sx; x < sx + 160 && x < W; ++x)
                    f->data[0][std::ptrdiff_t(y) * f->linesize[0] + x] = 235;
            for (int p = 1; p < 3; ++p)
                for (int y = 0; y < H / 2; ++y)
                    std::memset(f->data[p] + std::ptrdiff_t(y) * f->linesize[p], 128 + (p == 1 ? (i & 15) : -(y & 15)), W / 2);
        }, "libx264", {24, 1});
    }
    Clip c;
    c.path = src;
    c.out = secs * kSecond;
    c.interp.motion = 2;
    const ConformPlan pl = conform_plan(c, 0, 24, 30);
    g_unlink(pl.cache.c_str());
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
#if 1
    const bool ok = render_conform_cache(src, pl, nullptr, nullptr, &err, threads);
#else
    (void)threads;
    const bool ok = render_conform_cache(src, pl, nullptr, nullptr, &err);
#endif
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    int frames = 0;
    if (ok) {
        VideoSource v(pl.cache);
        for (const AVFrame *f = v.frame_at(0); f; f = v.next_frame())
            ++frames;
    }
    std::printf("optical flow %dx%d %d s (%d frames 24->30 fps), threads %d: %s %.2f s, %.2f output fps, %d frames out\n",
                W, H, secs, n, threads, ok ? "ok" : err.c_str(), s, frames / s, frames);
    std::printf("cache %s\n", pl.cache.c_str());
    return ok ? 0 : 1;
}
