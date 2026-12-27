// SPDX-License-Identifier: GPL-3.0-or-later
// Round 4 UI regressions: effect thumbnails follow grade and params,
// clip-body cache notices transition adjacency, short windows keep tracks
// reachable, and Tracking Cancel hides the progress dialog.

#include "../src/editor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/main_window.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/timeline_view.hpp"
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
#include <vector>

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

static Gtk::Image *find_gallery_image(Gtk::Widget &root) {
    if (auto *img = dynamic_cast<Gtk::Image *>(&root)) {
        auto pb = img->get_pixbuf();
        if (pb && pb->get_width() >= 70 && pb->get_width() <= 100)
            return img;
    }
    if (auto *box = dynamic_cast<Gtk::Container *>(&root)) {
        for (auto *ch : box->get_children())
            if (Gtk::Image *f = find_gallery_image(*ch))
                return f;
    }
    return nullptr;
}

static int pixbuf_sum(const Glib::RefPtr<Gdk::Pixbuf> &pb) {
    if (!pb)
        return 0;
    int s = 0;
    const int w = pb->get_width(), h = pb->get_height(), rs = pb->get_rowstride(), n = pb->get_n_channels();
    const guint8 *p = pb->get_pixels();
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            s += p[y * rs + x * n];
    return s;
}


int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-round4-ui-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    g_mkdir_with_parents((dir + "/config").c_str(), 0755);
    app_settings::set_bool("tour-seen", true);

    const std::string path = dir + "/a.mp4";
    testmedia::make_video(path, 160, 90, 30, 15, [](int n, int x, int y) { return 40 + n * 3 + ((x + y) & 15); });

    // ---- Bug 5: trimming or deleting the clip before rebuilds the transition body.
    {
        Editor ed;
        ed.project.width = 320;
        ed.project.height = 180;
        const int vt = ed.project.add_track(TrackKind::Video, "Video 1");
        Clip a;
        a.path = path;
        a.in = 0;
        a.out = kSecond;
        a.start = 0;
        a.source_length = 2 * kSecond;
        a.name = "A";
        Clip b = a;
        b.start = kSecond;
        b.name = "B";
        b.transition = kSecond / 2;
        const int ida = ed.project.add_clip(vt, a);
        const int idb = ed.project.add_clip(vt, b);
        Gtk::Window win;
        TimelineView tv(ed);
        win.add(tv);
        win.set_default_size(800, 300);
        win.show_all();
        pump_ms(300);
        tv.prefetch_clip_bodies();
        pump_ms(100);
        CHECK(tv.clip_body_cached(idb));
        tv.reset_perf_counters();
        ed.edit("Delete A", [&](Project &p) { return p.remove(ida, false); });
        pump_ms(200);
        tv.prefetch_clip_bodies();
        pump_ms(100);
        std::printf("clip body rebuilds after deleting previous %d cached=%d\n", tv.clip_body_builds(),
                    int(tv.clip_body_cached(idb)));
        CHECK(tv.clip_body_builds() >= 1);
        win.hide();
    }

    // ---- Bug 4: gallery thumbnails follow the clip grade.
    {
        Editor ed;
        ed.project.width = 160;
        ed.project.height = 90;
        const int vt = ed.project.add_track(TrackKind::Video, "Video 1");
        Clip c;
        c.path = path;
        c.in = 0;
        c.out = kSecond;
        c.start = 0;
        c.source_length = 2 * kSecond;
        c.name = "graded";
        const int id = ed.project.add_clip(vt, c);
        ed.select(id);
        Inspector ins(ed);
        Gtk::Window win;
        win.add(ins);
        win.set_default_size(360, 640);
        win.show_all();
        ins.show_effects_tab();
        pump_until([&] { return find_gallery_image(ins) != nullptr; }, 12000);
        pump_ms(600);
        Gtk::Image *img = find_gallery_image(ins);
        CHECK(img);
        const int before = img ? pixbuf_sum(img->get_pixbuf()) : 0;
        ed.edit("Grade", [&](Project &p) {
            Clip *cl = p.clip(id);
            if (!cl)
                return false;
            cl->grade.contrast = 1.8;
            cl->grade.temperature = 80;
            p.touch();
            return true;
        });
        pump_until(
            [&] {
                Gtk::Image *now = find_gallery_image(ins);
                return now && pixbuf_sum(now->get_pixbuf()) != before;
            },
            8000);
        img = find_gallery_image(ins);
        const int after = img ? pixbuf_sum(img->get_pixbuf()) : 0;
        std::printf("gallery thumb luma %d -> %d\n", before, after);
        CHECK(before > 0);
        CHECK(after > 0);
        CHECK(before != after);
        win.hide();
    }

    // ---- Bug 6: 800x600 keeps Export/inspector reachable; tracks scroll.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.set_default_size(800, 600);
        win.show_all();
        pump_ms(400);
        win.resize(800, 600);
        pump_ms(1400);
        CHECK(win.get_allocated_width() == 800);
        CHECK(win.get_allocated_height() == 600);
        CHECK(widget_onscreen(find_label(win, "Export"), win));
        CHECK(widget_onscreen(find_label(win, "Nothing selected"), win));
        if (Gtk::Widget *ins = find_label(win, "Nothing selected"))
            CHECK(ins->get_allocated_width() >= 80);
        CHECK(find_label(win, "Start a new video"));
        CHECK(widget_onscreen(find_label(win, "Start a new video"), win));
        if (Gtk::Widget *st = find_label(win, "Start a new video")) {
            int x = 0, y = 0;
            st->translate_coordinates(win, 0, 0, x, y);
            CHECK(y >= 0);
            CHECK(y + st->get_allocated_height() <= win.get_allocated_height());
        }
        CHECK(find_label(win, "Titles"));
        CHECK(find_label(win, "Video 1"));
        CHECK(find_label(win, "Video 2"));
        CHECK(find_label(win, "Audio 1"));
        CHECK(widget_onscreen(find_label(win, "Audio 1"), win));
        CHECK(find_label(win, "Audio 2"));
        Gtk::Widget *audio2 = find_label(win, "Audio 2");
        Gtk::ScrolledWindow *sc = nullptr;
        for (Gtk::Widget *p = audio2 ? audio2->get_parent() : nullptr; p; p = p->get_parent()) {
            if (auto *found = dynamic_cast<Gtk::ScrolledWindow *>(p)) {
                sc = found;
                break;
            }
        }
        std::printf("800x600 vscroll=%d audio2_on=%d\n", int(sc != nullptr), int(widget_onscreen(audio2, win)));
        if (!widget_onscreen(audio2, win)) {
            CHECK(sc);
            if (sc) {
                auto adj = sc->get_vadjustment();
                adj->set_value(std::max(0.0, adj->get_upper() - adj->get_page_size()));
                pump_ms(200);
            }
        }
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.hide();
    }

    // ---- Bug 6: 1280x720 shows Audio 2 without scrolling.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.set_default_size(1280, 720);
        win.show_all();
        pump_ms(400);
        win.resize(1280, 720);
        pump_ms(1400);
        std::printf("1280x720 audio2_on=%d\n", int(widget_onscreen(find_label(win, "Audio 2"), win)));
        CHECK(find_label(win, "Audio 2"));
        CHECK(widget_onscreen(find_label(win, "Export"), win));
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.hide();
    }

    // ---- Fresh 1440x900 launch shows Audio 2 without scrolling.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.set_default_size(1440, 900);
        win.show_all();
        pump_ms(400);
        win.resize(1440, 900);
        pump_ms(1400);
        std::printf("1440x900 audio2_on=%d\n", int(widget_onscreen(find_label(win, "Audio 2"), win)));
        CHECK(win.get_allocated_width() == 1440);
        CHECK(win.get_allocated_height() == 900);
        CHECK(find_label(win, "Audio 2"));
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.hide();
    }

    // ---- Resize keeps Audio 2 and the 800x600 start heading on screen.
    {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.set_default_size(1440, 900);
        win.show_all();
        pump_ms(400);
        win.resize(1440, 900);
        pump_ms(1400);
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.resize(1600, 1000);
        pump_ms(1400);
        CHECK(win.get_allocated_width() == 1600);
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.resize(1440, 900);
        pump_ms(1400);
        std::printf("resize 1440x900 audio2_on=%d start_on=%d\n",
                    int(widget_onscreen(find_label(win, "Audio 2"), win)),
                    int(widget_onscreen(find_label(win, "Start a new video"), win)));
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        CHECK(widget_onscreen(find_label(win, "Start a new video"), win));
        win.resize(1280, 720);
        pump_ms(1400);
        std::printf("resize 1280x720 audio2_on=%d\n", int(widget_onscreen(find_label(win, "Audio 2"), win)));
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.resize(800, 600);
        pump_ms(1400);
        std::printf("resize 800x600 audio1_on=%d start_on=%d\n",
                    int(widget_onscreen(find_label(win, "Audio 1"), win)),
                    int(widget_onscreen(find_label(win, "Start a new video"), win)));
        CHECK(widget_onscreen(find_label(win, "Start a new video"), win));
        CHECK(widget_onscreen(find_label(win, "Audio 1"), win));
        CHECK(find_label(win, "Audio 2"));
        if (!widget_onscreen(find_label(win, "Audio 2"), win)) {
            Gtk::Widget *audio2 = find_label(win, "Audio 2");
            Gtk::ScrolledWindow *sc = nullptr;
            for (Gtk::Widget *p = audio2 ? audio2->get_parent() : nullptr; p; p = p->get_parent()) {
                if (auto *found = dynamic_cast<Gtk::ScrolledWindow *>(p)) {
                    sc = found;
                    break;
                }
            }
            CHECK(sc);
            if (sc) {
                auto adj = sc->get_vadjustment();
                adj->set_value(std::max(0.0, adj->get_upper() - adj->get_page_size()));
                pump_ms(200);
            }
        }
        CHECK(widget_onscreen(find_label(win, "Audio 2"), win));
        win.hide();
    }

    // Live import must allocate the media tile, not leave a painted 1x1
    // event box that ignores clicks.
    {
        const std::string dir = testmedia::temp_dir("lve-round4-import-XXXXXX");
        g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
        g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
        g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
        g_mkdir_with_parents((dir + "/config").c_str(), 0755);
        const std::string path = dir + "/clip.mp4";
        testmedia::make_video(path, 160, 90, 15, 30, [](int n, int x, int) { return 40 + n + (x & 7); });

        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow win(opt);
        win.set_default_size(1440, 900);
        win.show_all();
        pump_ms(400);
        win.resize(1440, 900);
        pump_ms(800);
        win.editor().import_async(path);
        pump_until(
            [&] {
                Gtk::Widget *lab = find_label(win, "clip.mp4");
                return lab && lab->get_mapped() && lab->get_allocated_width() > 8;
            },
            8000);
        Gtk::Widget *lab = find_label(win, "clip.mp4");
        Gtk::Widget *tile = lab;
        while (tile && !dynamic_cast<Gtk::EventBox *>(tile))
            tile = tile->get_parent();
        std::printf("live import tile mapped=%d alloc=%dx%d\n", tile ? int(tile->get_mapped()) : 0,
                    tile ? tile->get_allocated_width() : -1, tile ? tile->get_allocated_height() : -1);
        CHECK(lab);
        CHECK(tile);
        CHECK(tile && tile->get_mapped());
        CHECK(tile && tile->get_allocated_width() > 40);
        CHECK(tile && tile->get_allocated_height() > 40);
        CHECK(widget_onscreen(tile, win));
        const int placed = win.editor().place(path, 0);
        CHECK(placed > 0);
        win.editor().select(placed);
        pump_until(
            [&] {
                Gtk::Widget *kind = find_label(win, "VIDEO  ·  Video 1");
                return kind && kind->get_mapped() && kind->get_allocated_width() > 40;
            },
            4000);
        Gtk::Widget *kind = find_label(win, "VIDEO  ·  Video 1");
        Gtk::Widget *empty = find_label(win, "Nothing selected");
        std::printf("inspector kind mapped=%d alloc=%dx%d empty_mapped=%d\n", kind ? int(kind->get_mapped()) : 0,
                    kind ? kind->get_allocated_width() : -1, kind ? kind->get_allocated_height() : -1,
                    empty ? int(empty->get_mapped()) : 0);
        CHECK(kind);
        CHECK(kind && kind->get_mapped());
        CHECK(kind && kind->get_allocated_width() > 40);
        CHECK(!empty || !empty->get_mapped());
        win.hide();
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    else
        std::printf("round4_ui OK\n");
    return failures ? 1 : 0;
}
