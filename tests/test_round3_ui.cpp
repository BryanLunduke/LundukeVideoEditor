// SPDX-License-Identifier: GPL-3.0-or-later
// Round 3 UI regressions: pending-media reload stays clean, and the main
// window is usable at 800×600 (inspector, Export, timeline tracks).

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

static Gtk::Widget *find_label(Gtk::Widget &root, const std::string &text) {
    if (auto *lab = dynamic_cast<Gtk::Label *>(&root))
        if (lab->get_text() == text)
            return lab;
    if (auto *btn = dynamic_cast<Gtk::Button *>(&root))
        if (btn->get_label() == text)
            return btn;
    if (auto *box = dynamic_cast<Gtk::Container *>(&root)) {
        for (auto *ch : box->get_children())
            if (Gtk::Widget *f = find_label(*ch, text))
                return f;
    }
    return nullptr;
}

static bool widget_onscreen(Gtk::Widget *w, Gtk::Window &win) {
    if (!w || !w->get_mapped() || !w->get_visible())
        return false;
    int x = 0, y = 0;
    if (!w->translate_coordinates(win, 0, 0, x, y))
        return false;
    return x >= 0 && y >= 0 && x + w->get_allocated_width() <= win.get_allocated_width() &&
           y + w->get_allocated_height() <= win.get_allocated_height() && w->get_allocated_width() > 8 &&
           w->get_allocated_height() > 8;
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-round3-ui-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    g_mkdir_with_parents((dir + "/config").c_str(), 0755);
    app_settings::set_bool("tour-seen", true);

    const std::string path = dir + "/a.mp4";
    testmedia::make_video(path, 128, 72, 15, 30, [](int n, int x, int) { return 40 + n + (x & 7); });

    // ---- Bug 2: load-time pending probe stays clean; Undo keeps the media.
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
        CHECK(!loaded.dirty());
        pump_until([&] {
            const MediaItem *m = loaded.project.media_item(path);
            return m && !m->pending && m->duration > 0;
        });
        std::printf("pending reload dirty=%d media=%zu undo=%d\n", int(loaded.dirty()), loaded.project.media.size(),
                    int(loaded.history.can_undo()));
        CHECK(!loaded.dirty());
        CHECK(loaded.project.media.size() == 1);
        CHECK(!loaded.history.can_undo());
        loaded.undo();
        CHECK(loaded.project.media.size() == 1);
        CHECK(loaded.project.media_item(path));
    }

    // ---- Bug 3: 800×600 shows inspector, Export and timeline tracks.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.set_default_size(800, 600);
        win.show_all();
        pump_ms(400);
        win.resize(800, 600);
        pump_ms(500);
        win.queue_draw();
        pump_ms(200);
        std::printf("allocated at 800x600: %dx%d\n", win.get_allocated_width(), win.get_allocated_height());
        CHECK(win.get_allocated_width() == 800);
        CHECK(win.get_allocated_height() == 600);

        Gtk::Widget *inspector = find_label(win, "Nothing selected");
        Gtk::Widget *export_btn = find_label(win, "Export");
        Gtk::Widget *video1 = find_label(win, "Video 1");
        Gtk::Widget *audio1 = find_label(win, "Audio 1");
        std::printf("inspector=%d export=%d video1=%d audio1=%d\n", int(widget_onscreen(inspector, win)),
                    int(widget_onscreen(export_btn, win)), int(widget_onscreen(video1, win)),
                    int(widget_onscreen(audio1, win)));
        CHECK(widget_onscreen(inspector, win));
        CHECK(widget_onscreen(export_btn, win));
        CHECK(widget_onscreen(video1, win));
        CHECK(widget_onscreen(audio1, win));

        g_mkdir_with_parents("/opt/cursor/artifacts", 0755);
        save_shot(win, "/opt/cursor/artifacts/window-800x600.png");
        win.hide();
    }

    // Larger layout still looks right when the screen can hold it.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.show_all();
        pump_ms(300);
        win.resize(1440, 900);
        pump_ms(500);
        if (win.get_allocated_width() >= 1400 && win.get_allocated_height() >= 800) {
            save_shot(win, "/opt/cursor/artifacts/window-1440x900.png");
            CHECK(find_label(win, "Export") && widget_onscreen(find_label(win, "Export"), win));
            CHECK(find_label(win, "Audio 1") && widget_onscreen(find_label(win, "Audio 1"), win));
        }
        win.hide();
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
