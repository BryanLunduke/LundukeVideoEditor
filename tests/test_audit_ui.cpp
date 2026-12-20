// SPDX-License-Identifier: GPL-3.0-or-later
// UI / editor regressions: async import undo and dedup, Shift+Delete keyframe,
// sequence switch mid-drag, volume-only key delete.

#include "../src/editor.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/ui/timeline_view.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glibmm.h>
#include <glib.h>

#include <atomic>
#include <cstdio>
#include <functional>
#include <string>

using namespace lve;

static void pump_until(const std::function<bool()> &done, int ms = 8000) {
    const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
    while (!done() && g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-audit-ui-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    const std::string path = dir + "/a.mp4";
    testmedia::make_video(path, 128, 72, 15, 30, [](int n, int x, int) { return 40 + n + (x & 7); });

    // ---- Async import is undoable; a second pending import is deduped.
    {
        Editor ed;
        std::atomic<int> probes{0};
        bool imported = false;
        ed.import_async(path, [&](bool ok, std::string) {
            imported = ok;
            ++probes;
        });
        bool second = false;
        ed.import_async(path, [&](bool ok, std::string) { second = ok; });
        CHECK(ed.project.media.size() == 1);
        pump_until([&] { return imported && second; });
        CHECK(imported && second);
        CHECK(ed.project.media_item(path) && !ed.project.media_item(path)->pending);
        CHECK(ed.history.can_undo());
        ed.undo();
        CHECK(!ed.project.media_item(path));
        (void)probes;
    }

    // ---- Removing a pending import reports cancelled, not success.
    {
        Editor ed;
        bool reported = false, ok_flag = true;
        std::string err = "x";
        ed.import_async(path, [&](bool ok, std::string e) {
            reported = true;
            ok_flag = ok;
            err = e;
        });
        CHECK(ed.project.media_item(path) && ed.project.media_item(path)->pending);
        CHECK(ed.edit("Remove from project", [&](Project &p) { return p.remove_media(path); }));
        pump_until([&] { return reported; });
        CHECK(reported);
        CHECK(!ok_flag);
        CHECK(err.empty());
        CHECK(!ed.project.media_item(path));
    }

    // ---- Save while import is pending keeps the path.
    {
        Editor ed;
        ed.import_async(path);
        CHECK(ed.project.media_item(path) && ed.project.media_item(path)->pending);
        const std::string lve = dir + "/pending.lve";
        std::string error;
        CHECK(ed.save(lve, &error));
        Project loaded;
        CHECK(load_project(lve, loaded, &error));
        CHECK(loaded.media_item(path) || (!loaded.media.empty() && loaded.media[0].path.find("a.mp4") != std::string::npos));
        pump_until([&] { return ed.project.media_item(path) && !ed.project.media_item(path)->pending; });
    }

    // ---- Shift+Delete with a keyframe selected deletes the key, not the clip.
    {
        Editor ed;
        const int v = ed.project.add_track(TrackKind::Video, "V1");
        Clip c;
        c.path = "a.mp4";
        c.out = 4 * kSecond;
        c.source_length = 4 * kSecond;
        const int id = ed.project.add_clip(v, c);
        ed.project.touch();
        TimelineView timeline(ed);
        ed.select(id);
        CHECK(timeline.add_key_at(id, kSecond));
        CHECK(timeline.jump_key(1) || timeline.has_key_selection());
        if (!timeline.has_key_selection()) {
            ed.set_playhead(0);
            CHECK(timeline.jump_key(1));
        }
        CHECK(timeline.has_key_selection());
        CHECK(timeline.delete_selected_key());
        CHECK(ed.project.clip(id));
        CHECK(!ed.project.clip(id)->has_keys("opacity") || ed.project.clip(id)->key_timeline_times().empty());
    }

    // ---- Volume point delete leaves other properties at the same time.
    {
        Editor ed;
        const int v = ed.project.add_track(TrackKind::Video, "V1");
        const int a = ed.project.add_track(TrackKind::Audio, "A1");
        Clip pic;
        pic.path = "a.mp4";
        pic.out = 4 * kSecond;
        pic.source_length = 4 * kSecond;
        const int vid = ed.project.add_clip(v, pic);
        Clip au = pic;
        const int aid = ed.project.add_clip(a, au);
        ed.project.clip(aid)->set_key("volume", kSecond, 0.5, 1000);
        ed.project.clip(aid)->set_key("opacity", kSecond, 0.4, 1000);
        ed.project.touch();
        TimelineView timeline(ed);
        ed.select(aid);
        CHECK(timeline.jump_key(1));
        CHECK(timeline.key_prop() == "volume");
        CHECK(timeline.delete_selected_key());
        CHECK(!ed.project.clip(aid)->has_keys("volume"));
        CHECK(ed.project.clip(aid)->has_keys("opacity"));
        (void)vid;
    }

    // ---- Sequence switch during a drag cannot restore the old snapshot.
    {
        Editor ed;
        const int v = ed.project.tracks.front().id;
        Clip c;
        c.path = "a.mp4";
        c.out = 2 * kSecond;
        c.source_length = 2 * kSecond;
        c.start = 0;
        const int id = ed.project.add_clip(v, c);
        ed.project.touch();
        TimelineView timeline(ed);
        timeline.begin_test_drag(id);
        CHECK(ed.dragging());
        const int s2 = ed.project.new_sequence("Two");
        CHECK(s2);
        CHECK(ed.switch_sequence(s2));
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        CHECK(ed.project.sequence_id == s2);
        // A later drag tick must not paste sequence 1 back.
        timeline.abort_drag();
        CHECK(ed.project.sequence_id == s2);
        CHECK(ed.project.clip(id) == nullptr);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
