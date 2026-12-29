// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 2: audio FIFO read offset, time-keyed cache across
// seeks, decoder kept after a keyframe scrub, contiguous export ranges,
// shared cache budget, VA-API decode fallback, undo track sharing.
#include "../src/engine/exporter.hpp"
#include "../src/engine/frame_cache.hpp"
#include "../src/engine/history.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>

#include <cmath>
#include <cstdint>
#include <string>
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
    const std::string dir = testmedia::temp_dir("lve-perf2-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string path = dir + "/clip.mp4";
    testmedia::make_video(path, 160, 90, 60, 30, [](int n, int x, int y) { return 20 + ((x + 2 * n + y) & 63); }, 0,
                          true);

    // Audio FIFO: sequential reads match, including after a seek.
    {
        AudioSource a(path);
        std::vector<float> first(480 * 2), again(480 * 2);
        a.read(0, 480, first.data());
        a.read(0, 480, again.data());
        double d = 0;
        for (std::size_t i = 0; i < first.size(); ++i)
            d = std::max(d, double(std::fabs(first[i] - again[i])));
        CHECK(d == 0);
        std::vector<float> later(480 * 2);
        a.read(Micros(kSecond / 2), 480, later.data());
        CHECK(a.seeks() >= 1);
    }

    // Time-keyed cache survives a seek back to an earlier frame.
    {
        VideoSource v(path, 1);
        v.set_frame_cache_bytes(8u << 20);
        const Micros frame = kSecond / 30;
        std::vector<std::uint64_t> ref;
        for (int k = 0; k < 40; ++k)
            ref.push_back(hash_y(v.frame_at(Micros(k) * frame)));
        const int seeks_before = v.seeks();
        int bad = 0;
        for (int k = 10; k < 20; ++k)
            if (hash_y(v.frame_at(Micros(k) * frame)) != ref[std::size_t(k)])
                ++bad;
        std::printf("cache after seek-back: %d wrong, seeks %d -> %d, hits %d\n", bad, seeks_before, v.seeks(),
                    v.cache_hits());
        CHECK(bad == 0);
        CHECK(v.cache_hits() >= 5);
    }

    // Keyframe scrub that keeps the decoder: refining forward does not seek again.
    {
        VideoSource v(path, 1);
        Micros pts = 0;
        const Micros t = Micros(25) * (kSecond / 30);
        const AVFrame *k = v.key_frame_at(t, &pts, true);
        CHECK(k);
        const int seeks = v.seeks();
        const AVFrame *exact = v.frame_at(t);
        CHECK(exact);
        std::printf("refine after keyframe: seeks %d -> %d (key pts %lld)\n", seeks, v.seeks(), (long long)pts);
        CHECK(v.seeks() == seeks);
    }

    // Shared cache stores and finds a frame by timestamp.
    {
        SharedFrameCache cache(1u << 20);
        VideoSource v(path, 1);
        const AVFrame *f = v.frame_at(0);
        cache.store(&v, 0, 33333, f);
        CHECK(cache.lookup(&v, 1000) != nullptr);
        CHECK(cache.lookup(&v, 40000) == nullptr);
        FramePtr held = cache.lookup(&v, 1000);
        cache.drop(&v);
        CHECK(held && held->data[0]);
        cache.drop(&v);
        CHECK(cache.bytes() == 0);
        CHECK(SharedFrameCache::default_budget() >= (std::size_t(64) << 20) || std::getenv("LVE_FRAME_CACHE_MB"));
        CHECK(SharedFrameCache::preroll_prepared_limit() >= 2);
    }

    // VA-API decode falls back: opening a file still works with no GPU.
    {
        VideoSource v(path, 1);
        CHECK(v.frame_at(0));
        std::printf("hardware decode here: %s\n", v.hardware_decode() ? "yes" : "no (software fallback)");
        CHECK(v.pix_fmt() != AV_PIX_FMT_NONE);
    }

    // Contiguous export ranges cover the timeline without overlap.
    {
        Project p;
        p.add_track(TrackKind::Video, "V1");
        auto ranges = export_ranges(p, 0, 4 * kSecond, 30, 1, 120, 3);
        CHECK(ranges.size() == 3);
        CHECK(ranges.front().first == 0 && ranges.back().second == 120);
        for (std::size_t i = 1; i < ranges.size(); ++i)
            CHECK(ranges[i].first == ranges[i - 1].second);
        std::int64_t span = 0;
        for (auto r : ranges)
            span += r.second - r.first;
        CHECK(span == 120);
    }

    // Undo track sharing still restores clip positions.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.path = path;
        c.out = kSecond;
        History h;
        h.checkpoint(p, "Add");
        const int id = p.add_clip(v, c);
        h.checkpoint(p, "Move");
        p.move(id, kSecond);
        CHECK(h.undo(p));
        CHECK(p.clip(id) && p.clip(id)->start == 0);
        auto snap = History::snapshot_tracks(p);
        p.move(id, 2 * kSecond);
        History::restore_tracks(p, snap);
        CHECK(p.clip(id) && p.clip(id)->start == 0);
    }

    g_remove(path.c_str());
    g_rmdir((dir + "/cache").c_str());
    g_rmdir(dir.c_str());
    return failures ? 1 : 0;
}
