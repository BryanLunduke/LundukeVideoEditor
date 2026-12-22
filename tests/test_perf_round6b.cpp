// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 6B: background stabilize, reverse GOP playback, shuttle
// audio, preroll graphs, layer pool, mixed-grade GPU LUTs, render-cache bar.
#include "../src/editor.hpp"
#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/shuttle_audio.hpp"
#include "../src/engine/stabilize.hpp"
#include "../src/preview/preview_engine.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glib.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace lve;
using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

static void pump_ms(int ms_wait) {
    const gint64 end = g_get_monotonic_time() + gint64(ms_wait) * 1000;
    while (g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(1000);
    }
}

static Clip media_clip(const std::string &path, Micros in, Micros out, Micros start) {
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = out;
    return c;
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-perf6b-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    app_settings::set_bool("tour-seen", true);

    const Micros S = kSecond;
    const std::string shake = dir + "/shake.mp4";
    testmedia::make_video(shake, 160, 90, 300, 30, [](int n, int x, int y) {
        const int ox = (n % 3) * 3, oy = (n % 2) * 2;
        return ((x + ox) / 10 + (y + oy) / 10) % 2 ? 210 : 30;
    }, 0, true);
    const std::string bpath = dir + "/b.mp4";
    testmedia::make_video(bpath, 160, 90, 60, 30, [](int n, int x, int) { return 40 + n + (x & 7); }, 0, true);

    // ---- Stabilize: preview returns immediately; background fills the .trf.
    if (filter_available("vidstabdetect") && filter_available("vidstabtransform")) {
        stabilize_reset_counters();
        Clip c = media_clip(shake, 4 * S, 6 * S, 0);
        c.source_length = 10 * S;
        c.effects.push_back(make_effect("stabilize"));
        c.effects.back().params["strength"] = 80;
        const auto t0 = Clock::now();
        const std::string preview = video_filter(c.effects.back(), 1.0, 160, 90, &c, true);
        const double preview_ms = ms(t0, Clock::now());
        std::printf("stabilize preview filter %.2f ms: %s\n", preview_ms, preview.c_str());
        CHECK(preview_ms < 80.0);
        CHECK(preview.find("vidstabtransform") == std::string::npos);
        CHECK(stabilize_wait_idle(15000));
        CHECK(stabilize_ready(c));
        CHECK(stabilize_last_from() <= c.in);
        CHECK(stabilize_last_to() >= c.out);
        std::printf("stabilize range %lld..%lld\n", (long long)stabilize_last_from(), (long long)stabilize_last_to());
        CHECK(stabilize_last_to() - stabilize_last_from() < 8 * S);  // clip range + pad, not the whole 10 s file
        const std::string ready = video_filter(c.effects.back(), 1.0, 160, 90, &c, true);
        CHECK(ready.find("vidstabtransform") != std::string::npos);

        // Cancel: disable by cancelling the path while a new range is queued.
        Clip c2 = c;
        c2.in = 0;
        c2.out = 10 * S;
        stabilize_request(c2);
        stabilize_cancel_path(shake);
        CHECK(stabilize_wait_idle(15000));

        // Export path still produces a real transform.
        const std::string exp = video_filter(c.effects.back(), 1.0, 160, 90, &c, false);
        CHECK(exp.find("vidstabtransform") != std::string::npos);
        std::printf("stabilize jobs started %d range %lld..%lld\n", stabilize_jobs_started(),
                    (long long)stabilize_last_from(), (long long)stabilize_last_to());
    } else {
        std::printf("vidstab not available; stabilize checks skipped\n");
    }

    // ---- Reverse playback decodes each GOP once.
    {
        VideoSource fwd(shake);
        fwd.set_frame_cache_bytes(32 << 20);
        fwd.set_keep_gop(true);
        fwd.set_reverse(true);
        const Micros frame = S / 30;
        // Land near the end, then walk backward across several GOPs (gop=10).
        fwd.frame_at(80 * frame);
        const int seeks0 = fwd.seeks();
        const int dec0 = fwd.decoded();
        const int gops0 = fwd.gop_fills();
        const auto t0 = Clock::now();
        int frames = 0;
        for (int i = 79; i >= 20; --i) {
            CHECK(fwd.frame_at(i * frame) != nullptr);
            ++frames;
        }
        const double rev_ms = ms(t0, Clock::now());
        const int seeks = fwd.seeks() - seeks0;
        const int decoded = fwd.decoded() - dec0;
        const int gops = fwd.gop_fills() - gops0;
        std::printf("reverse -1x: %d frames, %d seeks, %d decoded, %d GOP fills, %.2f ms/frame\n", frames, seeks,
                    decoded, gops, rev_ms / std::max(1, frames));
        CHECK(gops >= 1);
        CHECK(seeks <= gops + 2);
        CHECK(decoded < frames * 4);

        VideoSource hop(shake);
        hop.set_frame_cache_bytes(32 << 20);
        hop.set_keep_gop(true);
        hop.set_reverse(true);
        hop.frame_at(80 * frame);
        const int s1 = hop.seeks();
        const int g1 = hop.gop_fills();
        const auto t1 = Clock::now();
        int n2 = 0;
        for (int i = 78; i >= 20; i -= 2) {
            CHECK(hop.frame_at(i * frame) != nullptr);
            ++n2;
        }
        const double hop_ms = ms(t1, Clock::now());
        std::printf("reverse -2x: %d frames, %d seeks, %d GOP fills, %.2f ms/frame\n", n2, hop.seeks() - s1,
                    hop.gop_fills() - g1, hop_ms / std::max(1, n2));
        CHECK(hop.seeks() - s1 <= (hop.gop_fills() - g1) + 2);
    }

    // ---- Timeline shuttle audio at J/L speeds.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 30;
        p.fps_den = 1;
        const int vt = p.add_track(TrackKind::Video, "V1");
        const int at = p.add_track(TrackKind::Audio, "A1");
        Clip vc = media_clip(shake, 0, 2 * S, 0);
        vc.source_length = 10 * S;
        p.add_clip(vt, vc);
        p.add_clip(at, vc);
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        const std::int64_t len = av_rescale(p.duration(), AudioMixer::kRate, kSecond);
        ShuttleAudio sh(mix, len);
        sh.start(double(AudioMixer::kRate) * 0.5, -2.0);
        std::vector<float> buf(2048, 0.f);
        const int got = sh.render(buf.data(), 1024);
        CHECK(got > 0);
        CHECK(sh.speed() == -2.0);
        sh.start(0, 4.0);
        CHECK(sh.render(buf.data(), 1024) > 0);
        std::printf("shuttle audio reads %d\n", sh.reads());

        std::mutex mu;
        PreviewEngine eng(p, mu);
        eng.seek(S);
        pump_ms(40);
        eng.play(-2.0);
        pump_ms(80);
        CHECK(eng.playing());
        CHECK(eng.shuttle_audio() || !eng.sound_ok());
        eng.pause();
        eng.play(2.0);
        pump_ms(80);
        CHECK(eng.playing());
        eng.pause();
        std::printf("preview shuttle started and stopped cleanly\n");
    }

    // ---- Preroll warms the upcoming graph; layered decode uses the pool.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 30;
        p.fps_den = 1;
        const int vt = p.add_track(TrackKind::Video, "V1");
        const int v2 = p.add_track(TrackKind::Video, "V2");
        p.add_clip(vt, media_clip(shake, 0, S, 0));
        p.add_clip(vt, media_clip(bpath, 0, S, S));
        p.add_clip(v2, media_clip(bpath, 0, 2 * S, 0));
        CompositorOptions o;
        o.preview = true;
        o.gpu_grade = true;
        o.scale = 1.0;
        o.out_format = AV_PIX_FMT_RGBA;
        o.shared_cache = true;
        Compositor c(p, o);
        c.render(S / 2);
        c.preroll(S / 2, 2 * S);
        pump_ms(50);
        CHECK(c.graph_cached_for(S + S / 30));
        const int built0 = c.graphs_built();
        FramePtr f = c.render(S + S / 30);
        CHECK(f != nullptr);
        const int built1 = c.graphs_built();
        std::printf("graphs built after preroll %d after first post-cut frame %d (delta %d)\n", built0, built1,
                    built1 - built0);
        CHECK(built1 - built0 == 0);
        CHECK(c.layer_pool_jobs() >= 1);
        std::printf("layer pool jobs %d\n", c.layer_pool_jobs());
    }

    // ---- Mixed-grade crossfade stays off CPU lut3d.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 30;
        p.fps_den = 1;
        const int vt = p.add_track(TrackKind::Video, "V1");
        const int a = p.add_clip(vt, media_clip(shake, 0, S, 0));
        Clip in = media_clip(bpath, 0, S, S);
        in.transition = S / 2;
        const int b = p.add_clip(vt, in);
        p.clip(a)->grade.contrast = 1.3;
        p.clip(b)->grade.saturation = 0.4;
        p.touch();
        CompositorOptions gpu;
        gpu.preview = true;
        gpu.gpu_grade = true;
        gpu.out_format = AV_PIX_FMT_RGBA;
        gpu.scale = 1.0;
        Compositor c(p, gpu);
        const Micros at = S + S / 4;
        const std::string desc = c.describe(at);
        FramePtr f = c.render(at);
        CHECK(f != nullptr);
        CHECK(c.mixed_gpu_grade());
        CHECK(desc.find("lut3d") == std::string::npos);
        CHECK(c.preview_layer_a() != nullptr);
        CHECK(c.preview_layer_b() != nullptr);
        std::printf("mixed-grade describe has lut3d=%d mixed=%d\n", int(desc.find("lut3d") != std::string::npos),
                    int(c.mixed_gpu_grade()));
    }

    // ---- Timeline render-cache bar: missing -> ready, no paint-time disk IO.
    {
        Editor ed;
        TimelineView tv(ed);
        Gtk::Window win;
        win.set_default_size(800, 600);
        win.add(tv);
        win.show_all();
        pump_ms(40);
        ed.edit("clip", [&](Project &p) {
            const int vt = p.tracks.front().id;
            Clip c = media_clip(shake, 0, 2 * S, 0);
            c.source_length = 10 * S;
            c.effects.push_back(make_effect("stabilize"));
            p.add_clip(vt, c);
            return true;
        });
        const int id = ed.project.tracks.front().clips.back().id;
        const int before = int(clip_heavy_cache(*ed.project.clip(id)));
        std::printf("render bar before %d\n", before);
        CHECK(before == int(HeavyCache::Missing) || before == int(HeavyCache::Running));
        tv.refresh();
        pump_ms(40);
        if (filter_available("vidstabdetect")) {
            stabilize_ensure(*ed.project.clip(id));
            tv.refresh();
            pump_ms(40);
            const int after = tv.render_bar_state(id);
            std::printf("render bar after %d\n", after);
            CHECK(after == int(HeavyCache::Ready));
        }
        win.hide();
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    else
        std::printf("perf_round6b OK\n");
    return failures ? 1 : 0;
}
