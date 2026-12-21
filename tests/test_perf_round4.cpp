// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 4: GOP cache hits on a neighbourhood scrub, Half
// preview fast path, smart-copy eligibility, paused idle wait.
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <chrono>
#include <string>

using namespace lve;
using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

int main() {
    const std::string dir = testmedia::temp_dir("lve-perf4-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string path = dir + "/clip.mp4";
    testmedia::make_video(path, 160, 90, 60, 30, [](int n, int x, int y) { return 30 + ((x + 3 * n + y) & 63); }, 0,
                          true);

    Project p;
    p.width = 160;
    p.height = 90;
    const int v = p.add_track(TrackKind::Video, "V1");
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.name = "clip";
    c.in = 0;
    c.out = p.frame_time(60);
    c.start = 0;
    p.add_clip(v, c);

    // Neighbourhood scrub after a warm seek stays cheap (cache / GOP).
    {
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P;
        co.frame_cache_mb = 32;
        Compositor comp(p, co);
        Micros t = p.frame_time(20);
        comp.render(t);
        const auto a = Clock::now();
        for (int i = 0; i < 8; ++i) {
            t += (i % 2 ? -1 : 1) * p.frame_time(1);
            FramePtr f = comp.render(t);
            CHECK(f && f->width == 160);
        }
        const double dt = ms(a, Clock::now());
        std::printf("neighbourhood 8 frames %.2f ms\n", dt);
        CHECK(dt < 80.0);
    }

    // Half size takes the fast path (scale in swscale, no graph).
    {
        CompositorOptions half;
        half.scale = 0.5;
        half.fast_scaling = true;
        half.out_format = AV_PIX_FMT_RGBA;
        Compositor h(p, half);
        FramePtr f = h.render(p.frame_time(4));
        CHECK(f && f->width == 80 && f->height == 44);
        CHECK(h.fast_frames() >= 1);
        CHECK(h.graphs_built() == 0);
    }

    // Straight-cut export stream-copies when the source matches.
    {
        ExportSettings es;
        es.path = dir + "/copy.mp4";
        es.loudnorm = false;
        es.loudness_target = 0;
        es.speed = "veryfast";
        es.captions = CaptionExport::None;
        const ExportResult er = export_project(p, es);
        CHECK(er.ok);
        CHECK(er.frames >= 50);
        std::printf("export smart_copy=%d frames=%ld wall=%.3f codec=%s\n", int(er.smart_copy), er.frames, er.wall_seconds,
                    er.video_codec.c_str());
        // 160x90 test media is not  the project... project is 160x90, source is 160x90.
        // Smart copy requires H.264; make_video uses the app Writer (libx264).
        CHECK(er.smart_copy);
    }

    // A title on top refuses smart copy and still exports.
    {
        Project titled = p;
        const int ov = titled.add_track(TrackKind::Overlay, "T");
        Clip title;
        title.kind = ClipKind::Text;
        title.text.text = "Hi";
        title.in = 0;
        title.out = titled.frame_time(60);
        title.start = 0;
        titled.add_clip(ov, title);
        ExportSettings es;
        es.path = dir + "/titled.mp4";
        es.loudnorm = false;
        es.captions = CaptionExport::None;
        es.speed = "ultrafast";
        const ExportResult er = export_project(titled, es);
        CHECK(er.ok);
        CHECK(!er.smart_copy);
    }

    return failures ? 1 : 0;
}
