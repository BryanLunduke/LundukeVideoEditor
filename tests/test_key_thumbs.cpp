// SPDX-License-Identifier: GPL-3.0-or-later
// Perf round 1, item 1: keyframe-only thumbnails decode one picture per
// thumbnail and, where the keyframes fall on the thumbnail times, give the
// same strip as the exact frames. Waveform peaks come from their own lane.
#include "../src/engine/analyzer.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cairo.h>
#include <glib.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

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

static ThumbStrip strip_for(const std::string &cache, const MediaItem &m, bool exact) {
    g_setenv("LVE_CACHE_DIR", cache.c_str(), TRUE);
    if (exact)
        g_setenv("LVE_EXACT_THUMBS", "1", TRUE);
    else
        g_unsetenv("LVE_EXACT_THUMBS");
    ThumbStrip s;
    {
        Analyzer an;
        an.add(m);
        CHECK(an.wait_idle(60000));
        CHECK(an.thumbs(m.path, s));
    }
    g_unsetenv("LVE_EXACT_THUMBS");
    return s;
}

int main() {
    const std::string dir = testmedia::temp_dir("lve-kthumbs-XXXXXX");
    const std::string path = dir + "/k.mp4";
    const int W = 320, H = 180, N = 150, FPS = 30;
    {
        WriterOptions o;
        o.width = W;
        o.height = H;
        o.fps = AVRational{FPS, 1};
        o.audio = false;
        o.x264_preset = "fast";
        o.crf = 18;
        o.gop = 30;  // a keyframe on every whole second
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
                    std::memset(f->data[p] + y * f->linesize[p], std::uint8_t(100 + n % 50), std::size_t(W / 2));
            f->pts = n;
            wr.video(f.get());
        }
        wr.finish();
    }

    // key_frame_at: the keyframe at or before t, one picture decoded each.
    {
        VideoSource exact(path, 1), key(path, 1);
        for (int s = 0; s < 5; ++s) {
            const Micros t = Micros(s) * kSecond + kSecond / 2;  // mid-GOP
            Micros kp = -1;
            const AVFrame *k = key.key_frame_at(t, &kp);
            CHECK(k != nullptr);
            CHECK(kp <= t && kp >= Micros(s) * kSecond - 1000);
            CHECK(hash_y(k) == hash_y(exact.frame_at(kp)));
        }
        std::printf("key_frame_at: 5 thumbnails, %d pictures decoded\n", key.decoded());
        CHECK(key.decoded() == 5);
        // Normal reading still works after keyframe reads.
        CHECK(hash_y(key.frame_at(2 * kSecond + 10 * kSecond / FPS)) == hash_y(exact.frame_at(2 * kSecond + 10 * kSecond / FPS)));
    }

    // The analyzer's keyframe strip equals the exact-frame strip here.
    MediaItem m;
    std::string err;
    CHECK(probe_media(path, m, &err));
    const ThumbStrip a = strip_for(dir + "/cache-key", m, false);
    const ThumbStrip b = strip_for(dir + "/cache-exact", m, true);
    CHECK(a.count == 5 && b.count == 5 && a.w == b.w && a.h == b.h);
    cairo_surface_t *sa = cairo_image_surface_create_from_png(a.png.c_str());
    cairo_surface_t *sb = cairo_image_surface_create_from_png(b.png.c_str());
    int maxd = 0;
    const int stride = cairo_image_surface_get_stride(sa);
    const unsigned char *pa = cairo_image_surface_get_data(sa), *pb = cairo_image_surface_get_data(sb);
    for (int y = 0; y < a.h; ++y)
        for (int x = 0; x < 4 * a.w * a.count; ++x)
            maxd = std::max(maxd, std::abs(int(pa[y * stride + x]) - int(pb[y * stride + x])));
    std::printf("keyframe strip vs exact strip: max difference %d\n", maxd);
    CHECK(maxd <= 1);
    cairo_surface_destroy(sa);
    cairo_surface_destroy(sb);

    // The waveform lane: peaks for an audio file.
    const std::string wav = dir + "/tone.wav";
    testmedia::make_audio(wav, 3.0, [](std::int64_t i) { return float(0.5 * std::sin(i * 0.05)); });
    MediaItem am;
    CHECK(probe_media(wav, am, &err));
    g_setenv("LVE_CACHE_DIR", (dir + "/cache-peaks").c_str(), TRUE);
    {
        Analyzer an;
        an.add(am);
        CHECK(an.wait_idle(60000));
        auto pk = an.peaks(wav);
        CHECK(pk && pk->size() >= 300);
        int loud = 0;
        for (auto v : *pk)
            loud += v > 100;
        std::printf("peaks: %zu buckets, %d loud\n", pk->size(), loud);
        CHECK(loud > 250);
    }
    std::printf("key_thumbs OK\n");
    return 0;
}
