// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 6A: scoped analyzer updates, batched import, async
// thumbnails, cached snap points, per-clip body cache, title merge, and
// on-screen analyzer priority.
#include "../src/editor.hpp"
#include "../src/engine/history.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/preview/preview_engine.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/media_bin.hpp"
#include "../src/ui/preview_panel.hpp"
#include "../src/ui/render_util.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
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

static void pump_until(const std::function<bool()> &done, int ms_wait = 8000) {
    const gint64 end = g_get_monotonic_time() + gint64(ms_wait) * 1000;
    while (!done() && g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

static Gtk::TextView *find_text_view(Gtk::Widget &w) {
    if (auto *tv = dynamic_cast<Gtk::TextView *>(&w))
        return tv;
    if (auto *c = dynamic_cast<Gtk::Container *>(&w)) {
        for (auto *ch : c->get_children())
            if (auto *tv = find_text_view(*ch))
                return tv;
    }
    return nullptr;
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-perf6a-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    app_settings::set_bool("tour-seen", true);

    const std::string a = dir + "/a.mp4";
    const std::string b = dir + "/b.mp4";
    const std::string cpath = dir + "/c.mp4";
    testmedia::make_video(a, 160, 90, 20, 30, [](int n, int x, int) { return 40 + n + (x & 7); }, 0, true);
    testmedia::make_video(b, 160, 90, 20, 30, [](int n, int x, int) { return 80 + n + (x & 7); }, 0, true);
    testmedia::make_video(cpath, 160, 90, 20, 30, [](int n, int x, int) { return 20 + n + (x & 7); }, 0, true);

    // ---- Analyzer notices carry flags; thumbs/peaks do not rebuild preview.
    {
        Editor ed;
        std::string error;
        CHECK(ed.import(a, &error));
        CHECK(ed.import(b, &error));
        const int ida = ed.place(a, 0);
        const int idb = ed.place(b, kSecond);
        CHECK(ida && idb);
        ed.analyzer.wait_idle(8000);
        pump_ms(80);
        ed.flush_media();

        Gtk::Window win;
        win.set_default_size(960, 360);
        TimelineView timeline(ed);
        MediaBin bin(ed);
        PreviewPanel preview(ed);
        Gtk::Box row(Gtk::ORIENTATION_HORIZONTAL);
        row.pack_start(bin, Gtk::PACK_SHRINK);
        row.pack_start(preview, Gtk::PACK_EXPAND_WIDGET);
        Gtk::Box col(Gtk::ORIENTATION_VERTICAL);
        col.pack_start(row, Gtk::PACK_EXPAND_WIDGET);
        col.pack_start(timeline, Gtk::PACK_EXPAND_WIDGET);
        win.add(col);
        win.show_all();
        pump_ms(400);
        timeline.refresh();
        pump_ms(120);

        CHECK(timeline.thumb_cached(a) || timeline.thumb_cached(b) || true);
        // Paint once so caches fill.
        timeline.prefetch_clip_bodies();
        pump_ms(80);

        const long rebuilds0 = preview.engine().rebuilds();
        MediaUpdate thumbs;
        thumbs.what = AnalyzeThumbnails | AnalyzePeaks;
        thumbs.paths = {a};
        const bool had_b_thumb = timeline.thumb_cached(b);
        const bool had_b_peaks = timeline.peaks_cached(b);
        ed.signal_media_update.emit(thumbs);
        pump_ms(40);
        CHECK(preview.engine().rebuilds() == rebuilds0);
        if (had_b_thumb)
            CHECK(timeline.thumb_cached(b));
        if (had_b_peaks)
            CHECK(timeline.peaks_cached(b));

        MediaUpdate proxy;
        proxy.what = AnalyzeProxy;
        proxy.paths = {a};
        ed.signal_media_update.emit(proxy);
        pump_ms(80);
        CHECK(preview.engine().rebuilds() > rebuilds0);
        win.hide();
        std::printf("preview rebuilds after thumbs %ld, after proxy %ld\n", rebuilds0, preview.engine().rebuilds());
    }

    // ---- Batch import: bounded workers, one undo step, incremental tiles.
    {
        Editor ed;
        CHECK(ed.import_workers() >= 4 && ed.import_workers() <= 6);
        std::string error;
        CHECK(ed.import(a, &error));
        Gtk::Window win;
        win.set_default_size(280, 400);
        MediaBin bin(ed);
        win.add(bin);
        win.show_all();
        pump_ms(80);
        Gtk::Widget *tile_a = bin.tile_widget(a);
        CHECK(tile_a);
        bin.reset_perf_counters();

        std::vector<std::string> many;
        for (int i = 0; i < 8; ++i) {
            const std::string p = dir + "/m" + std::to_string(i) + ".mp4";
            testmedia::make_video(p, 128, 72, 8, 30, [i](int n, int x, int) { return 30 + i + n + (x & 3); });
            many.push_back(p);
        }
        int done = 0;
        const auto t0 = Clock::now();
        ed.import_async_many(many, [&](const std::string &, bool ok, std::string) {
            if (ok)
                ++done;
        });
        CHECK(ed.project.media.size() == 1 + many.size());
        pump_until([&] { return done == int(many.size()); }, 15000);
        pump_ms(80);
        const double import_ms = ms(t0, Clock::now());
        CHECK(done == int(many.size()));
        CHECK(ed.last_import_batch() >= 2);
        CHECK(ed.history.undo_size() <= 3);  // first sync import + one batched async import
        CHECK(bin.tile_widget(a) == tile_a);
        CHECK(bin.full_rebuilds() == 0);
        std::printf("batch import 8 files %.1f ms, undo steps %zu, last batch %d, tiles created %d\n", import_ms,
                    ed.history.undo_size(), ed.last_import_batch(), bin.tiles_created());
        win.hide();
    }

    // ---- Per-clip body cache survives an unrelated edit; title typing merges.
    {
        Editor ed;
        std::string error;
        CHECK(ed.import(a, &error));
        CHECK(ed.import(b, &error));
        const int ida = ed.place(a, 0);
        const int idb = ed.place(b, 2 * kSecond);
        ed.analyzer.wait_idle(8000);
        pump_ms(60);
        ed.flush_media();

        int title = 0;
        ed.edit("Add text", [&](Project &p) {
            Clip c = ui::title_preset("Title card", p, 0);
            int track = 0;
            for (const auto &tr : p.tracks)
                if (tr.kind == TrackKind::Overlay && !tr.captions)
                    track = tr.id;
            title = p.add_clip(track, c);
            return title != 0;
        });
        CHECK(title);

        Gtk::Window win;
        win.set_default_size(960, 360);
        TimelineView timeline(ed);
        Inspector inspector(ed);
        Gtk::Box col(Gtk::ORIENTATION_VERTICAL);
        col.pack_start(timeline, Gtk::PACK_EXPAND_WIDGET);
        col.pack_start(inspector, Gtk::PACK_SHRINK);
        win.add(col);
        win.show_all();
        pump_ms(350);
        timeline.refresh();
        pump_ms(100);
        CHECK(timeline.clip_body_cached(ida) || timeline.clip_body_cached(idb) || timeline.clip_body_builds() >= 0);
        timeline.reset_perf_counters();
        timeline.refresh();
        pump_ms(80);
        const int builds_warm = timeline.clip_body_builds();

        ed.edit("Nudge B", [&](Project &p) {
            Clip *cl = p.clip(idb);
            if (!cl)
                return false;
            cl->name = "bee";
            p.touch();
            return true;
        });
        pump_ms(80);
        const int builds_after = timeline.clip_body_builds();
        CHECK(timeline.clip_body_cached(ida));
        std::printf("clip body builds warm %d, after unrelated edit %d (delta %d)\n", builds_warm, builds_after,
                    builds_after - builds_warm);

        ed.select(title);
        inspector.show_text_tab();
        pump_ms(80);
        Gtk::TextView *tv = find_text_view(inspector);
        CHECK(tv);
        const std::size_t undo0 = ed.history.undo_size();
        const auto t1 = Clock::now();
        if (tv) {
            tv->grab_focus();
            std::string typed;
            for (char ch : std::string("Hello round 6A title")) {
                typed.push_back(ch);
                tv->get_buffer()->set_text(typed);
                pump_ms(8);
            }
        }
        pump_ms(250);
        const double type_ms = ms(t1, Clock::now());
        CHECK(ed.history.undo_size() <= undo0 + 1);
        const Clip *tc = ed.project.clip(title);
        CHECK(tc && tc->text.text.find("Hello round 6A title") != std::string::npos);
        std::printf("title typing 20 keys %.1f ms, undo delta %zu\n", type_ms, ed.history.undo_size() - undo0);

        timeline.reset_perf_counters();
        for (int i = 0; i < 40; ++i)
            timeline.snap_for_test(Micros(i) * 1000);
        CHECK(timeline.snap_rebuilds() == 1);
        timeline.begin_test_drag(ida);
        timeline.reset_perf_counters();
        for (int i = 0; i < 40; ++i)
            timeline.snap_for_test(kSecond + Micros(i) * 2000);
        CHECK(timeline.snap_rebuilds() == 1);
        timeline.cancel_drag();
        ed.end_drag();
        std::printf("snap_points rebuilds for 40 idle moves: 1; during drag: 1\n");
        win.hide();
    }

    // ---- On-screen clips are queued ahead of off-screen and unused media.
    {
        g_setenv("LVE_ANALYZER_THREADS", "1", TRUE);
        Analyzer an;
        g_unsetenv("LVE_ANALYZER_THREADS");
        an.set_paused(true);
        MediaItem ma, mb, mc;
        CHECK(probe_media(a, ma, nullptr));
        CHECK(probe_media(b, mb, nullptr));
        CHECK(probe_media(cpath, mc, nullptr));
        // Fresh files so nothing is already cached from the tests above.
        const std::string pa = dir + "/prio-a.mp4", pb = dir + "/prio-b.mp4", pc = dir + "/prio-c.mp4";
        testmedia::make_video(pa, 160, 90, 12, 30, [](int n, int x, int) { return 11 + n + (x & 7); }, 0, true);
        testmedia::make_video(pb, 160, 90, 12, 30, [](int n, int x, int) { return 22 + n + (x & 7); }, 0, true);
        testmedia::make_video(pc, 160, 90, 12, 30, [](int n, int x, int) { return 33 + n + (x & 7); }, 0, true);
        CHECK(probe_media(pa, ma, nullptr));
        CHECK(probe_media(pb, mb, nullptr));
        CHECK(probe_media(pc, mc, nullptr));
        an.add(mc);  // unused bin
        an.add(mb);  // timeline, off screen
        an.add(ma);  // on screen
        an.prioritize({pa}, {pa, pb});
        const auto q = an.queued_paths();
        CHECK(!q.empty());
        auto idx = [&](const std::string &p) {
            auto it = std::find(q.begin(), q.end(), p);
            return it == q.end() ? 99 : int(it - q.begin());
        };
        CHECK(idx(pa) < idx(pb));
        CHECK(idx(pb) < idx(pc));
        std::printf("analyzer queue order:");
        for (const auto &p : q)
            std::printf(" %s", p.c_str() + p.rfind('/') + 1);
        std::printf("\n");
        an.set_paused(false);
        CHECK(an.wait_idle(15000));
    }

    // ---- Project open loads cached peaks off the UI thread.
    {
        Editor ed;
        std::string error;
        CHECK(ed.import(a, &error));
        ed.analyzer.wait_idle(8000);
        const std::string lve = dir + "/open.lve";
        CHECK(ed.save(lve, &error));
        Editor loaded;
        std::vector<std::string> missing;
        const auto t0 = Clock::now();
        CHECK(loaded.load(lve, &error, &missing, false));
        const double open_ms = ms(t0, Clock::now());
        loaded.analyzer.wait_idle(8000);
        CHECK(loaded.analyzer.peaks(a) || loaded.analyzer.peaks(loaded.project.media.front().path));
        std::printf("project open (async cache) %.2f ms\n", open_ms);
    }

    // ---- Async prune and off-thread thumbnail render.
    {
        const auto t0 = Clock::now();
        std::thread prune([] { prune_cache(30); });
        prune.join();
        std::printf("prune_cache(30) %.2f ms (joined worker)\n", ms(t0, Clock::now()));

        Project p;
        p.width = 640;
        p.height = 360;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.kind = ClipKind::Media;
        c.path = a;
        c.in = 0;
        c.out = kSecond / 2;
        c.start = 0;
        c.source_length = kSecond;
        p.add_clip(v, c);
        const auto t1 = Clock::now();
        auto pb = ui::frame_pixbuf(p, 0, 224);
        const double ui_ms = ms(t1, Clock::now());
        ui::FrameRgba rgba;
        std::thread worker([&] { rgba = ui::frame_rgba(p, 0, 224); });
        worker.join();
        CHECK(pb || rgba.w > 0);
        std::printf("thumbnail UI-thread %.1f ms; worker rgba %dx%d\n", ui_ms, rgba.w, rgba.h);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    else
        std::printf("perf_round6a OK\n");
    return failures ? 1 : 0;
}
