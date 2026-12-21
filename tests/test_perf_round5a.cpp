// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 5A: LRU caches, track-sharing copies, scrub pause,
// gallery keys that ignore the playhead, and a timeline paint smoke test.
#include "../src/editor.hpp"
#include "../src/engine/history.hpp"
#include "../src/preview/preview_engine.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/lru_cache.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glib.h>

#include <chrono>
#include <string>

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

static Project fat_project(int n) {
    Project p;
    p.width = 1920;
    p.height = 1080;
    const int v = p.add_track(TrackKind::Video, "V1");
    p.add_track(TrackKind::Audio, "A1");
    for (int i = 0; i < n; ++i) {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = "/tmp/clip.mp4";
        c.name = "clip";
        c.in = 0;
        c.out = kSecond;
        c.start = Micros(i) * kSecond;
        c.source_length = kSecond;
        p.add_clip(v, c);
    }
    return p;
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-perf5a-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    app_settings::set_bool("tour-seen", true);

    // LRU keeps the newest entries and drops one at a time.
    {
        LruCache<std::string, int> cache(3);
        cache.put("a", 1);
        cache.put("b", 2);
        cache.put("c", 3);
        CHECK(cache.get("a") && *cache.get("a") == 1);
        cache.put("d", 4);
        CHECK(cache.size() == 3);
        CHECK(!cache.contains("b"));
        CHECK(cache.contains("a") && cache.contains("c") && cache.contains("d"));
        LruCache<std::string, int> bytes(0, 10);
        bytes.put("x", 1, 6);
        bytes.put("y", 2, 6);
        CHECK(bytes.size() == 1);
        CHECK(bytes.contains("y"));
    }

    // Track-sharing copy keeps unchanged tracks and still matches a full copy.
    {
        Project src = fat_project(40);
        Project dst = src;
        src.tracks[0].clips[0].xf.opacity = 0.25;
        src.touch();
        const auto a = Clock::now();
        for (int i = 0; i < 50; ++i)
            History::assign_sharing(dst, src);
        const double shared = ms(a, Clock::now());
        CHECK(dst.tracks[0].clips[0].xf.opacity == 0.25);
        CHECK(dst.tracks[1].clips.empty());
        CHECK(dst.revision() == src.revision());
        Project full = src;
        CHECK(full.tracks[0].clips.size() == dst.tracks[0].clips.size());
        std::printf("assign_sharing 50x %.2f ms\n", shared);

        History::TrackSnap s0 = History::snapshot_tracks(src);
        src.tracks[0].name = "V1b";
        History::TrackSnap s1 = History::snapshot_tracks(src, &s0);
        CHECK(s1.tracks.size() == s0.tracks.size());
        CHECK(s1.tracks[1].get() == s0.tracks[1].get());
        CHECK(s1.tracks[0].get() != s0.tracks[0].get());
    }

    // Edits still undo after the track-sharing snapshot path.
    {
        Editor ed;
        const int before = ed.project.count_tracks(TrackKind::Overlay);
        ed.edit("Add track", [](Project &p) {
            p.add_track(TrackKind::Overlay, "T");
            return true;
        });
        CHECK(ed.project.count_tracks(TrackKind::Overlay) == before + 1);
        ed.undo();
        CHECK(ed.project.count_tracks(TrackKind::Overlay) == before);
        ed.redo();
        CHECK(ed.project.count_tracks(TrackKind::Overlay) == before + 1);
        bool failed = ed.edit("Nope", [](Project &) { return false; });
        CHECK(!failed);
        CHECK(ed.project.count_tracks(TrackKind::Overlay) == before + 1);
    }

    // Preview seek marks the engine as scrubbing; analyzer pause is public.
    {
        Project p = fat_project(2);
        std::mutex mu;
        PreviewEngine eng(p, mu);
        CHECK(!eng.scrubbing());
        eng.seek(kSecond / 2);
        CHECK(eng.scrubbing());
        Analyzer an;
        CHECK(!an.paused());
        an.set_paused(true);
        CHECK(an.paused());
        an.set_paused(false);
        CHECK(!an.paused());
    }

    // Timeline paints, zooms, and selection without crashing.
    {
        const std::string path = dir + "/clip.mp4";
        testmedia::make_video(path, 160, 90, 20, 30, [](int n, int x, int) { return 40 + n + (x & 7); }, 0, true);
        Editor ed;
        std::string error;
        CHECK(ed.import(path, &error));
        const int id = ed.place(path, 0);
        ed.analyzer.wait_idle(4000);
        Gtk::Window win;
        win.set_default_size(960, 360);
        TimelineView timeline(ed);
        win.add(timeline);
        win.show_all();
        pump_ms(300);
        timeline.refresh();
        pump_ms(80);
        const double z0 = timeline.zoom();
        timeline.set_zoom(z0 * 1.6, -1, true);
        pump_ms(220);
        timeline.set_zoom(z0, -1, false);
        ed.select(id);
        pump_ms(180);
        CHECK(timeline.zoom() > 0);

        Inspector inspector(ed);
        Gtk::Window iw;
        iw.set_default_size(320, 520);
        iw.add(inspector);
        iw.show_all();
        inspector.show_effects_tab();
        pump_ms(200);
        for (int i = 0; i < 8; ++i) {
            ed.set_playhead(ed.project.frame_time(i), false);
            pump_ms(20);
        }
        pump_ms(200);
        iw.hide();
        win.hide();
    }

    return failures ? 1 : 0;
}
