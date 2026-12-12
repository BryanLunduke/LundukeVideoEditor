// SPDX-License-Identifier: GPL-3.0-or-later
// Perf round 1, items 8 and 9: the recent-frame cache and skipping
// non-reference pictures after a forward seek give exactly the frames a
// plain sequential decode gives, at every time, forwards and backwards.
#include "../src/engine/media.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cstdint>
#include <random>
#include <vector>

using namespace lve;

static std::uint64_t hash_y(const AVFrame *f) {
    std::uint64_t h = 1469598103934665603ull;
    for (int y = 0; y < f->height; ++y)
        for (int x = 0; x < f->width; ++x) {
            h ^= f->data[0][std::ptrdiff_t(y) * f->linesize[0] + x];
            h *= 1099511628211ull;
        }
    return h;
}

int main() {
    const std::string dir = testmedia::temp_dir("lve-fcache-XXXXXX");
    const std::string path = dir + "/b.mp4";
    const int W = 192, H = 108, N = 150, FPS = 30;
    {
        // Long GOP with B-frames (x264 "fast"), like camera footage.
        WriterOptions o;
        o.width = W;
        o.height = H;
        o.fps = AVRational{FPS, 1};
        o.audio = false;
        o.x264_preset = "fast";
        o.crf = 18;
        o.gop = 60;
        Writer wr(path, o);
        for (int n = 0; n < N; ++n) {
            FramePtr f = make_frame();
            f->width = W;
            f->height = H;
            f->format = AV_PIX_FMT_YUV420P;
            av_frame_get_buffer(f.get(), 0);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    f->data[0][y * f->linesize[0] + x] = std::uint8_t(30 + ((x + 3 * n) & 63) + ((y / 12 + n) & 7) * 15);
            for (int p = 1; p < 3; ++p)
                for (int y = 0; y < H / 2; ++y)
                    std::memset(f->data[p] + y * f->linesize[p], 128, std::size_t(W / 2));
            f->pts = n;
            wr.video(f.get());
        }
        wr.finish();
    }
    // The reference: every frame, in order.
    std::vector<std::pair<Micros, std::uint64_t>> ref;
    {
        VideoSource v(path, 1);
        for (const AVFrame *f = v.frame_at(0); f; f = v.next_frame())
            ref.push_back({v.pts(), hash_y(f)});
    }
    CHECK(int(ref.size()) == N);
    auto expect = [&](Micros t) {
        t += 1000;
        std::uint64_t h = ref.front().second;
        for (const auto &r : ref)
            if (r.first <= t)
                h = r.second;
        return h;
    };
    const Micros frame = kSecond / FPS;

    // Random jumps both ways (forward seeks skip non-reference pictures).
    {
        VideoSource v(path);
        v.set_frame_cache_bytes(16u << 20);
        std::mt19937 rng(11);
        std::uniform_int_distribution<int> d(0, N - 1);
        int bad = 0;
        for (int i = 0; i < 200; ++i) {
            const Micros t = Micros(d(rng)) * frame + (i % 3) * frame / 3;
            if (hash_y(v.frame_at(t)) != expect(t))
                ++bad;
        }
        std::printf("random jumps: %d wrong of 200, %d seeks, %d cache hits\n", bad, v.seeks(), v.cache_hits());
        CHECK(bad == 0);
    }
    // Stepping backwards one frame at a time is served from the cache.
    {
        VideoSource v(path);
        v.set_frame_cache_bytes(16u << 20);
        int bad = 0;
        v.frame_at(Micros(140) * frame);
        const int seeks0 = v.seeks();
        for (int k = 139; k >= 20; --k)
            if (hash_y(v.frame_at(Micros(k) * frame)) != expect(Micros(k) * frame))
                ++bad;
        std::printf("step back 120 frames: %d wrong, %d seeks, %d cache hits\n", bad, v.seeks() - seeks0, v.cache_hits());
        CHECK(bad == 0);
        CHECK(v.cache_hits() >= 100);
        CHECK(v.seeks() - seeks0 <= 6);
        // Then forward again: the decoder carries on.
        for (int k = 20; k < 60; ++k)
            if (hash_y(v.frame_at(Micros(k) * frame)) != expect(Micros(k) * frame))
                ++bad;
        CHECK(bad == 0);
    }
    // No cache (export): the same frames.
    {
        VideoSource v(path);
        int bad = 0;
        for (int k = N - 1; k >= 0; k -= 7)
            if (hash_y(v.frame_at(Micros(k) * frame)) != expect(Micros(k) * frame))
                ++bad;
        CHECK(bad == 0);
        CHECK(v.cache_hits() == 0);
    }
    g_remove(path.c_str());
    g_rmdir(dir.c_str());
    return failures ? 1 : 0;
}
