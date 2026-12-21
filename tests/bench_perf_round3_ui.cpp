// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 3 UI harness: timeline / minimap redraw cost and idle
// plus playback CPU of the main window.
//
//   xvfb-run -a bench_perf_round3_ui PROJECT.lve [--out FILE]

#include "../src/editor.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/main_window.hpp"
#include "../src/ui/theme.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"

#include <gtkmm.h>
#include <glib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

using Clock = std::chrono::steady_clock;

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

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: bench_perf_round3_ui PROJECT.lve [--out FILE]\n");
        return 2;
    }
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string project = argv[1];
    const std::string out_path = opt(argc, argv, "--out", "");
    FILE *out = nullptr;
    if (!out_path.empty())
        out = std::fopen(out_path.c_str(), "w");

    g_setenv("LVE_CACHE_DIR", "/tmp/lve-perf3-ui-cache", TRUE);
    app_settings::set_bool("tour-seen", true);

    Editor ed;
    std::string error;
    std::vector<std::string> missing;
    if (!ed.load(project, &error, &missing, false)) {
        std::fprintf(stderr, "load: %s\n", error.c_str());
        return 1;
    }

    Gtk::Window win;
    win.set_default_size(1280, 720);
    TimelineView timeline(ed);
    win.add(timeline);
    win.show_all();
    pump_ms(400);
    timeline.zoom_to_fit();
    pump_ms(200);

    auto force_draw = [&] {
        timeline.queue_draw();
        if (auto w = win.get_window())
            w->invalidate(true);
        // Drain the paint so the timed section includes the actual draw.
        // Force the paint now so the timer includes the draw, without the
        // 4 ms of sleeps the round 3 harness added around every sample.
        if (auto w = win.get_window())
            gdk_window_process_updates(w->gobj(), TRUE);
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
    };

    // Full layer rebuild (zoom/scroll/edit).
    std::vector<double> rebuild, playhead;
    for (int i = 0; i < 30; ++i) {
        timeline.refresh();
        const auto a = Clock::now();
        force_draw();
        rebuild.push_back(ms(a, Clock::now()));
    }
    // Playhead-only paints (cached clip layer).
    const lve::Micros step = ed.project.frame_time(1);
    for (int i = 0; i < 60; ++i) {
        ed.set_playhead(step * (i % 40), false);
        const auto a = Clock::now();
        // Playhead-only: the view already dirty-rects the strip.
        if (auto w = win.get_window())
            gdk_window_process_updates(w->gobj(), TRUE);
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        playhead.push_back(ms(a, Clock::now()));
    }
    const Pct qr = pct(rebuild), qp = pct(playhead);
    line(out, "timeline  layer rebuild  median %.2f ms  p95 %.2f ms  mean %.2f ms\n", qr.median, qr.p95, qr.mean);
    line(out, "timeline  playhead tick  median %.2f ms  p95 %.2f ms  mean %.2f ms\n", qp.median, qp.p95, qp.mean);

    win.hide();

    // Idle and playback CPU of the real window.
    WindowOptions wo;
    wo.open = project;
    wo.no_recovery = true;
    MainWindow main(wo);
    main.show_all();
    // Thumbnails, waveforms and proxies run in the analyzer; wait them out
    // so idle CPU is the paused editor.
    // Wait until thumbs, peaks and proxies are done so idle is the paused
    // editor, not the analyzer. Cap at 40 s.
    for (int i = 0; i < 80 && main.editor().analyzer.status().queued > 0; ++i)
        pump_ms(500);
    main.editor().analyzer.wait_idle(2000);
    pump_ms(500);

    auto cpu_pct = [&](int wait_ms) {
        const long t0 = cpu_ticks();
        const auto w0 = Clock::now();
        pump_ms(wait_ms);
        const long t1 = cpu_ticks();
        const double wall = ms(w0, Clock::now()) / 1000.0;
        const double hz = double(sysconf(_SC_CLK_TCK));
        return 100.0 * double(t1 - t0) / hz / std::max(1e-6, wall);
    };

    const double idle = cpu_pct(3000);
    line(out, "cpu       idle (paused window)  %.1f %% of one core over 3.0 s\n", idle);
    // Per-thread idle snapshot (clk_tck resolution).
    {
        const pid_t pid = getpid();
        auto ticks_of = [&](std::map<std::string, long> &outm) {
            gchar *dir = g_strdup_printf("/proc/%d/task", int(pid));
            GDir *d = g_dir_open(dir, 0, nullptr);
            g_free(dir);
            if (!d)
                return;
            while (const char *tid = g_dir_read_name(d)) {
                gchar *sp = g_strdup_printf("/proc/%d/task/%s/stat", int(pid), tid);
                gchar *cp = g_strdup_printf("/proc/%d/task/%s/comm", int(pid), tid);
                gchar *stat = nullptr, *comm = nullptr;
                if (g_file_get_contents(sp, &stat, nullptr, nullptr) && g_file_get_contents(cp, &comm, nullptr, nullptr)) {
                    long ut = 0, st = 0;
                    // comm can contain spaces inside parentheses; skip to the last ')'
                    const char *rp = std::strrchr(stat, ')');
                    if (rp) {
                        std::sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &ut, &st);
                        std::string name = comm;
                        while (!name.empty() && (name.back() == '\n' || name.back() == '\r'))
                            name.pop_back();
                        outm[std::string(tid) + " " + name] = ut + st;
                    }
                }
                g_free(stat);
                g_free(comm);
                g_free(sp);
                g_free(cp);
            }
            g_dir_close(d);
        };
        std::map<std::string, long> a, b;
        ticks_of(a);
        pump_ms(2000);
        ticks_of(b);
        const double hz = double(sysconf(_SC_CLK_TCK));
        for (const auto &kv : b) {
            const long dlt = kv.second - a[kv.first];
            if (dlt > 0)
                line(out, "cpu       idle thread %-24s %.2f %%\n", kv.first.c_str(), 100.0 * double(dlt) / hz / 2.0);
        }
    }

    // Playback: find PreviewPanel through the window is awkward; drive the
    // playhead as the preview would and keep the window mapped.
    const auto play0 = Clock::now();
    const long c0 = cpu_ticks();
    for (int i = 0; i < 90; ++i) {
        ed.set_playhead(step * i, true);
        pump_ms(33);
    }
    const long c1 = cpu_ticks();
    const double play_wall = ms(play0, Clock::now()) / 1000.0;
    const double hz = double(sysconf(_SC_CLK_TCK));
    const double play = 100.0 * double(c1 - c0) / hz / std::max(1e-6, play_wall);
    line(out, "cpu       playhead playback     %.1f %% of one core over %.2f s\n", play, play_wall);

    if (out)
        std::fclose(out);
    return 0;
}
