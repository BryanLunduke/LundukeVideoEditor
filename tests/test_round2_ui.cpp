// SPDX-License-Identifier: GPL-3.0-or-later
// Round 2 UI regressions: pending media reload, and the main window at 800×600.

#include "../src/editor.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/main_window.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glibmm.h>
#include <glib.h>
#include <gdkmm/pixbuf.h>

#include <cstdio>
#include <functional>
#include <string>
#include <sys/stat.h>

using namespace lve;

static void pump_until(const std::function<bool()> &done, int ms = 8000) {
    const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
    while (!done() && g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

static void pump_ms(int ms) {
    const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
    while (g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

static void save_shot(Gtk::Window &win, const std::string &path) {
    Glib::RefPtr<Gdk::Window> gw = win.get_window();
    CHECK(gw);
    if (!gw)
        return;
    const int w = win.get_allocated_width(), h = win.get_allocated_height();
    Glib::RefPtr<Gdk::Pixbuf> pb = Gdk::Pixbuf::create(gw, 0, 0, w, h);
    CHECK(pb);
    if (pb)
        pb->save(path, "png");
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-round2-ui-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    g_mkdir_with_parents((dir + "/config").c_str(), 0755);
    app_settings::set_bool("tour-seen", true);

    const std::string path = dir + "/a.mp4";
    testmedia::make_video(path, 128, 72, 15, 30, [](int n, int x, int) { return 40 + n + (x & 7); });

    // ---- Bug 3: reload a project saved with pending media.
    {
        Editor ed;
        ed.import_async(path);
        CHECK(ed.project.media_item(path) && ed.project.media_item(path)->pending);
        const std::string lve = dir + "/pending.lve";
        std::string error;
        CHECK(ed.save(lve, &error));
        pump_until([&] { return ed.project.media_item(path) && !ed.project.media_item(path)->pending; });

        Editor loaded;
        std::vector<std::string> missing;
        CHECK(loaded.load(lve, &error, &missing, false));
        CHECK(loaded.project.media_item(path) || !loaded.project.media.empty());
        const MediaItem *before = loaded.project.media_item(path);
        if (!before && !loaded.project.media.empty())
            before = &loaded.project.media[0];
        CHECK(before);
        pump_until([&] {
            const MediaItem *m = loaded.project.media_item(path);
            if (!m && !loaded.project.media.empty())
                m = &loaded.project.media[0];
            return m && !m->pending && m->duration > 0 && !m->codecs.empty() && m->codecs != "Reading…";
        });
        const MediaItem *after = loaded.project.media_item(path);
        if (!after && !loaded.project.media.empty())
            after = &loaded.project.media[0];
        CHECK(after);
        if (after) {
            std::printf("reloaded pending: pending=%d duration=%lld codecs=%s\n", int(after->pending),
                        (long long)after->duration, after->codecs.c_str());
            CHECK(!after->pending);
            CHECK(after->duration > 0);
            CHECK(!after->codecs.empty() && after->codecs != "Reading…");
        }
        // Concurrent import_async of the same path is still deduped.
        Editor again;
        bool first = false, second = false;
        again.import_async(path, [&](bool ok, std::string) { first = ok; });
        again.import_async(path, [&](bool ok, std::string) { second = ok; });
        CHECK(again.project.media.size() == 1);
        pump_until([&] { return first && second; });
        CHECK(first && second);
    }

    // ---- Bug 4: the main window shrinks to 800×600.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.show_all();
        pump_ms(400);

        int min_w = 0, nat_w = 0, min_h = 0, nat_h = 0;
        win.get_preferred_width(min_w, nat_w);
        win.get_preferred_height(min_h, nat_h);
        std::printf("preferred min %dx%d natural %dx%d\n", min_w, min_h, nat_w, nat_h);
        CHECK(min_w <= 800);
        CHECK(min_h <= 600);

        g_mkdir_with_parents("/opt/cursor/artifacts", 0755);
        win.resize(1440, 900);
        pump_ms(500);
        win.queue_draw();
        pump_ms(200);
        std::printf("allocated at 1440x900: %dx%d\n", win.get_allocated_width(), win.get_allocated_height());
        CHECK(win.get_allocated_width() == 1440);
        CHECK(win.get_allocated_height() == 900);
        save_shot(win, "/opt/cursor/artifacts/window-1440x900.png");

        win.resize(800, 600);
        pump_ms(500);
        win.queue_draw();
        pump_ms(200);
        std::printf("allocated at 800x600: %dx%d\n", win.get_allocated_width(), win.get_allocated_height());
        CHECK(win.get_allocated_width() == 800);
        CHECK(win.get_allocated_height() == 600);
        save_shot(win, "/opt/cursor/artifacts/window-800x600.png");
        win.hide();
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
