// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 5A harness: hidden-scopes preview tax, timeline zoom
// and clip redraw, waveform/filmstrip paint, effects-gallery scrub, and
// project snapshot copies.
//
//   xvfb-run -a bench_perf_round5a [--out FILE]

#include "../src/editor.hpp"
#include "../src/engine/history.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/main_window.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/preview_panel.hpp"
#include "../src/ui/theme.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <cstdarg>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

using Clock = std::chrono::steady_clock;
using namespace lve;

namespace {

double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

struct Pct {
    double median = 0, p95 = 0, max = 0, mean = 0;
};
Pct pct(std::vector<double> v) {
    Pct p{};
    if (v.empty())
        return p;
    std::sort(v.begin(), v.end());
    p.median = v[v.size() / 2];
    p.p95 = v[std::min(v.size() - 1, std::size_t(v.size() * 0.95))];
    p.max = v.back();
    double s = 0;
    for (double x : v)
        s += x;
    p.mean = s / v.size();
    return p;
}

void pump_ms(int ms_wait) {
    const gint64 end = g_get_monotonic_time() + gint64(ms_wait) * 1000;
    while (g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(1000);
    }
}

void pump_until(const std::function<bool()> &done, int ms_wait = 8000) {
    const gint64 end = g_get_monotonic_time() + gint64(ms_wait) * 1000;
    while (!done() && g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

long cpu_ticks() {
    std::ifstream in("/proc/self/stat");
    std::string skip;
    long utime = 0, stime = 0;
    for (int i = 0; i < 13; ++i)
        in >> skip;
    in >> utime >> stime;
    return utime + stime;
}

void line(FILE *out, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::fflush(stdout);
    if (out) {
        va_start(ap, fmt);
        std::vfprintf(out, fmt, ap);
        va_end(ap);
        std::fflush(out);
    }
}

std::string opt(int argc, char **argv, const char *name, const std::string &def) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0)
            return argv[i + 1];
    return def;
}

Gtk::Window *find_scopes() {
    for (Gtk::Window *w : Gtk::Window::list_toplevels())
        if (w && w->get_title() == "Scopes")
            return w;
    return nullptr;
}

Project fat_project(int clips_per_track) {
    Project p;
    p.width = 1920;
    p.height = 1080;
    const int v = p.add_track(TrackKind::Video, "V1");
    const int a = p.add_track(TrackKind::Audio, "A1");
    for (int i = 0; i < clips_per_track; ++i) {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = "/tmp/clip.mp4";
        c.name = "clip " + std::to_string(i);
        c.in = 0;
        c.out = 2 * kSecond;
        c.start = Micros(i) * 2 * kSecond;
        c.source_length = 2 * kSecond;
        p.add_clip(v, c);
        Clip s = c;
        s.link = 0;
        p.add_clip(a, s);
    }
    return p;
}

}  // namespace

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string out_path = opt(argc, argv, "--out", "");
    FILE *out = nullptr;
    if (!out_path.empty())
        out = std::fopen(out_path.c_str(), "w");

    const std::string dir = testmedia::temp_dir("lve-perf5a-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    g_mkdir_with_parents((dir + "/config").c_str(), 0755);
    app_settings::set_bool("tour-seen", true);
    set_simple_interface(false);

    const std::string video = dir + "/v.mp4";
    const std::string audio = dir + "/a.mp4";
    testmedia::make_video(video, 640, 360, 45, 30, [](int n, int x, int y) { return 40 + ((x + n + y) & 63); }, 0, true);
    testmedia::make_video(audio, 160, 90, 45, 30, [](int n, int x, int) { return 30 + n + (x & 7); }, 0, true);

    // ---- Hidden scopes: YUV→RGBA conversion tax after the window is closed.
    {
        // Isolated conversion cost matching PreviewPanel::on_frame on master:
        // a fresh sws_getContext every 960x540 YUV frame.
        FramePtr src = make_frame();
        src->width = 1920;
        src->height = 1080;
        src->format = AV_PIX_FMT_YUV420P;
        av_frame_get_buffer(src.get(), 32);
        FramePtr rgba = make_frame();
        rgba->width = 1920;
        rgba->height = 1080;
        rgba->format = AV_PIX_FMT_RGBA;
        av_frame_get_buffer(rgba.get(), 32);
        const int n = 40;
        auto a = Clock::now();
        for (int i = 0; i < n; ++i) {
            SwsContext *sws = sws_getContext(src->width, src->height, AV_PIX_FMT_YUV420P, rgba->width, rgba->height,
                                             AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
            sws_scale(sws, src->data, src->linesize, 0, src->height, rgba->data, rgba->linesize);
            sws_freeContext(sws);
        }
        const double fresh = ms(a, Clock::now()) / n;
        SwsContext *cached = sws_getContext(src->width, src->height, AV_PIX_FMT_YUV420P, rgba->width, rgba->height,
                                            AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        a = Clock::now();
        for (int i = 0; i < n; ++i)
            sws_scale(cached, src->data, src->linesize, 0, src->height, rgba->data, rgba->linesize);
        const double reuse = ms(a, Clock::now()) / n;
        sws_freeContext(cached);
        a = Clock::now();
        for (int i = 0; i < n; ++i) {
            volatile int sink = src->data[0][i];
            (void)sink;
        }
        const double skip = ms(a, Clock::now()) / n;
        line(out, "scopes    yuv-rgba fresh-ctx     %.3f ms/frame\n", fresh);
        line(out, "scopes    yuv-rgba reused-ctx    %.3f ms/frame\n", reuse);
        line(out, "scopes    yuv-rgba skip          %.3f ms/frame\n", skip);
    }

    // PreviewPanel frame callback: on_picture set (scopes hooked) vs unset.
    {
        Editor ed;
        std::string error;
        ed.import(video, &error);
        ed.place(video, 0);
        ed.analyzer.wait_idle(4000);
        Gtk::Window win;
        win.set_default_size(640, 360);
        PreviewPanel panel(ed);
        win.add(panel);
        win.show_all();
        pump_ms(400);
        auto seek_cost = [&](int n) {
            const auto a = Clock::now();
            for (int i = 0; i < n; ++i) {
                panel.seek(ed.project.frame_time(i % 20));
                const gint64 until = g_get_monotonic_time() + 80000;
                while (g_get_monotonic_time() < until) {
                    while (Glib::MainContext::get_default()->iteration(false)) {
                    }
                    g_usleep(1000);
                }
            }
            return ms(a, Clock::now()) / n;
        };
        const double bare = seek_cost(16);
        int pics = 0;
        panel.on_picture = [&](const AVFrame *) { ++pics; };
        const double hooked = seek_cost(16);
        panel.on_picture = nullptr;
        const double unhooked = seek_cost(16);
        line(out, "scopes    preview seek bare      %.3f ms/frame\n", bare);
        line(out, "scopes    preview seek hooked    %.3f ms/frame  pics %d\n", hooked, pics);
        line(out, "scopes    preview seek unhooked  %.3f ms/frame\n", unhooked);
        win.hide();
    }

    // Live window: open scopes, hide them, then play and time UI-thread work.
    {
        const std::string proj = dir + "/live.lve";
        {
            Editor ed;
            std::string error;
            ed.import(video, &error);
            ed.place(video, 0);
            ed.save(proj, &error);
        }
        WindowOptions wo;
        wo.open = proj;
        wo.no_recovery = true;
        wo.quality = "half";
        MainWindow win(wo);
        win.show_all();
        pump_ms(600);
        win.editor().analyzer.wait_idle(4000);
        pump_ms(200);

        auto play_cost = [&](const char *label) {
            win.editor().set_playhead(0, false);
            pump_ms(150);
            const long t0 = cpu_ticks();
            const auto w0 = Clock::now();
            // Drive preview by stepping the playhead the way a seek/play would.
            for (int i = 0; i < 24; ++i) {
                win.editor().set_playhead(win.editor().project.frame_time(i), false);
                pump_ms(20);
            }
            const long t1 = cpu_ticks();
            const double wall = ms(w0, Clock::now());
            const double hz = double(sysconf(_SC_CLK_TCK));
            const double cpu = 100.0 * double(t1 - t0) / hz / std::max(1e-6, wall / 1000.0);
            line(out, "scopes    %-22s cpu %.1f %%  wall %.1f ms\n", label, cpu, wall);
            return cpu;
        };

        play_cost("never-opened");
        win.activate_action("win.scopes");
        pump_ms(300);
        if (Gtk::Window *sc = find_scopes())
            sc->hide();
        pump_ms(150);
        play_cost("opened-then-hidden");
        win.hide();
    }

    // ---- Timeline zoom animation and clip redraw.
    {
        Editor ed;
        std::string error;
        ed.import(video, &error);
        for (int i = 0; i < 8; ++i)
            ed.place(video, Micros(i) * ed.project.frame_time(45));
        ed.import(audio, &error);
        ed.place(audio, 0);
        ed.analyzer.wait_idle(6000);

        Gtk::Window win;
        win.set_default_size(1280, 420);
        TimelineView timeline(ed);
        win.add(timeline);
        win.show_all();
        pump_ms(400);
        timeline.zoom_to_fit();
        pump_ms(250);

        auto force_draw = [&] {
            timeline.queue_draw();
            if (auto w = win.get_window()) {
                w->invalidate(true);
                gdk_window_process_updates(w->gobj(), TRUE);
            }
            while (Glib::MainContext::get_default()->iteration(false)) {
            }
        };

        std::vector<double> rebuild, zoom, select;
        for (int i = 0; i < 20; ++i) {
            timeline.refresh();
            const auto a = Clock::now();
            force_draw();
            rebuild.push_back(ms(a, Clock::now()));
        }
        const double z0 = timeline.zoom();
        timeline.set_zoom(z0 * 1.8, -1, true);
        for (int i = 0; i < 12; ++i) {
            pump_ms(12);
            const auto a = Clock::now();
            force_draw();
            zoom.push_back(ms(a, Clock::now()));
        }
        pump_ms(200);
        int clip_ids[8];
        int nclips = 0;
        for (const auto &t : ed.project.tracks)
            for (const auto &c : t.clips)
                if (nclips < 8)
                    clip_ids[nclips++] = c.id;
        for (int i = 0; i < nclips; ++i) {
            ed.select(clip_ids[i]);
            const auto a = Clock::now();
            force_draw();
            select.push_back(ms(a, Clock::now()));
        }
        const Pct rb = pct(rebuild), zm = pct(zoom), sl = pct(select);
        line(out, "timeline  layer rebuild     median %.2f ms  p95 %.2f ms  mean %.2f ms\n", rb.median, rb.p95, rb.mean);
        line(out, "timeline  zoom anim frame   median %.2f ms  p95 %.2f ms  mean %.2f ms\n", zm.median, zm.p95, zm.mean);
        line(out, "timeline  clip select paint median %.2f ms  p95 %.2f ms  mean %.2f ms\n", sl.median, sl.p95, sl.mean);

        // Waveform + filmstrip: zoom in so many tiles and bars are visible.
        timeline.set_zoom(80, 0, false);
        pump_ms(80);
        std::vector<double> wave;
        for (int i = 0; i < 16; ++i) {
            timeline.refresh();
            const auto a = Clock::now();
            force_draw();
            wave.push_back(ms(a, Clock::now()));
        }
        const Pct wv = pct(wave);
        line(out, "timeline  wave+film paint   median %.2f ms  p95 %.2f ms  mean %.2f ms\n", wv.median, wv.p95, wv.mean);
        win.hide();
    }

    // ---- Effects gallery scrub.
    {
        Editor ed;
        std::string error;
        ed.import(video, &error);
        const int id = ed.place(video, 0);
        ed.select(id);
        ed.analyzer.wait_idle(4000);

        Gtk::Window win;
        win.set_default_size(360, 640);
        Inspector inspector(ed);
        win.add(inspector);
        win.show_all();
        inspector.show_effects_tab();
        pump_ms(400);
        // Warm the gallery once.
        pump_ms(800);

        auto drain_idle = [&] {
            gint64 last = g_get_monotonic_time();
            const gint64 cap = last + 250000;
            while (g_get_monotonic_time() < cap) {
                bool ran = false;
                while (Glib::MainContext::get_default()->iteration(false))
                    ran = true;
                if (!ran && g_get_monotonic_time() - last > 15000)
                    break;
                if (ran)
                    last = g_get_monotonic_time();
                g_usleep(1000);
            }
        };
        drain_idle();
        const auto a = Clock::now();
        for (int i = 0; i < 20; ++i) {
            ed.set_playhead(ed.project.frame_time(i), false);
            drain_idle();
        }
        const double scrub = ms(a, Clock::now());
        line(out, "gallery   20-step scrub     %.2f ms wall\n", scrub);
        win.hide();
    }

    // ---- Project edit / preview revision copies.
    {
        Project p = fat_project(800);
        const int n = 200;
        auto a = Clock::now();
        std::size_t sink = 0;
        for (int i = 0; i < n; ++i) {
            Project before = p;
            sink += before.tracks.size() + before.revision();
            p.tracks[0].clips[0].xf.opacity = 0.5 + 0.001 * i;
            p.touch();
        }
        const double full = ms(a, Clock::now()) / n;
        line(out, "project   full copy         %.3f ms  (%zu clips, sink %zu)\n", full, p.tracks[0].clips.size(), sink);

        History::TrackSnap snap = History::snapshot_tracks(p);
        a = Clock::now();
        for (int i = 0; i < n; ++i) {
            History::TrackSnap s = History::snapshot_tracks(p);
            sink += s.tracks.size();
            p.tracks[0].clips[0].xf.opacity = 0.4 + 0.001 * i;
        }
        const double tracks = ms(a, Clock::now()) / n;
        line(out, "project   track snapshot    %.3f ms\n", tracks);

        a = Clock::now();
        Project snapshot;
        for (int i = 0; i < n; ++i) {
            snapshot = p;
            sink += snapshot.revision();
            p.touch();
        }
        const double rev = ms(a, Clock::now()) / n;
        line(out, "project   revision assign   %.3f ms  bytes~%zu\n", rev, approx_bytes(p));
        Project shared = p;
        a = Clock::now();
        for (int i = 0; i < n; ++i) {
            p.tracks[0].clips[0].xf.opacity = 0.3 + 0.001 * i;
            p.touch();
            History::assign_sharing(shared, p);
            sink += shared.revision();
        }
        const double share_ms = ms(a, Clock::now()) / n;
        line(out, "project   assign_sharing    %.3f ms\n", share_ms);
        (void)snap;
        (void)sink;
    }

    if (out)
        std::fclose(out);
    return 0;
}
