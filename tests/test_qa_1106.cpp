// SPDX-License-Identifier: GPL-3.0-or-later
// 1.1.0-6: inspector pages fit their width without horizontal scrolling.

#include "../src/editor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/timeline.hpp"
#include "../src/main_window.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/theme.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"

#include <gtkmm.h>

#include <cstdio>
#include <functional>
#include <string>

using namespace lve;

static void pump_ms(int ms) {
    const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
    while (g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

static Gtk::ScrolledWindow *visible_page_scroll(Gtk::Widget &w) {
    if (!w.get_visible())
        return nullptr;
    if (auto *stack = dynamic_cast<Gtk::Stack *>(&w)) {
        if (Gtk::Widget *page = stack->get_visible_child())
            return visible_page_scroll(*page);
        return nullptr;
    }
    if (auto *sc = dynamic_cast<Gtk::ScrolledWindow *>(&w))
        return sc;
    if (auto *c = dynamic_cast<Gtk::Container *>(&w)) {
        for (auto *ch : c->get_children())
            if (auto *sc = visible_page_scroll(*ch))
                return sc;
    }
    return nullptr;
}

static int content_min_width(Gtk::ScrolledWindow &sc) {
    Gtk::Widget *child = sc.get_child();
    if (!child)
        return 0;
    if (auto *bin = dynamic_cast<Gtk::Bin *>(child))
        if (Gtk::Widget *inner = bin->get_child())
            child = inner;
    int min_w = 0, nat_w = 0;
    child->get_preferred_width(min_w, nat_w);
    return min_w;
}

static bool page_fits(Inspector &inspector, const char *name) {
    pump_ms(200);
    Gtk::ScrolledWindow *sc = visible_page_scroll(inspector);
    CHECK(sc);
    if (!sc)
        return false;
    const int min_w = content_min_width(*sc);
    const int vp = sc->get_allocated_width();
    double upper = 0, page = 0;
    if (sc->get_hadjustment()) {
        upper = sc->get_hadjustment()->get_upper();
        page = sc->get_hadjustment()->get_page_size();
    }
    std::printf("%s min=%d viewport=%d hadj=%.0f/%.0f\n", name, min_w, vp, upper, page);
    CHECK(min_w <= vp);
    CHECK(upper <= page + 1.0);
    return min_w <= vp && upper <= page + 1.0;
}

static Gtk::Widget *find_inspector(Gtk::Widget &w) {
    if (w.get_style_context()->has_class("lve-inspector"))
        return &w;
    if (auto *c = dynamic_cast<Gtk::Container *>(&w)) {
        for (auto *ch : c->get_children())
            if (Gtk::Widget *found = find_inspector(*ch))
                return found;
    }
    return nullptr;
}

int main(int argc, char **argv) {
    const std::string cfg = std::string("/tmp/lve-qa1106-") + std::to_string(getpid());
    g_mkdir_with_parents(cfg.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", cfg.c_str(), 1);

    Gtk::Main kit(argc, argv);
    theme::apply();

    Editor ed;
    const int v = ed.project.add_track(TrackKind::Video, "V1");
    const int a = ed.project.add_track(TrackKind::Audio, "A1");
    const int titles = ed.project.add_track(TrackKind::Video, "T1");

    Clip video;
    video.path = "a.mp4";
    video.name = "Studio A-roll.mp4";
    video.out = 6 * kSecond;
    video.source_length = 6 * kSecond;
    video.effects.push_back(make_effect("brightness"));
    const int vid = ed.project.add_clip(v, video);

    Clip audio;
    audio.path = "music.m4a";
    audio.name = "music.m4a";
    audio.out = 6 * kSecond;
    audio.source_length = 6 * kSecond;
    const int aid = ed.project.add_clip(a, audio);

    Clip title;
    title.kind = ClipKind::Text;
    title.name = "Title";
    title.text.text = "Desk Tour";
    title.out = 4 * kSecond;
    const int tid = ed.project.add_clip(titles, title);

    Inspector inspector(ed);
    inspector.set_simple_mode(false);
    Gtk::ScrolledWindow sc;
    sc.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    sc.set_min_content_width(220);
    sc.set_propagate_natural_width(false);
    sc.add(inspector);
    Gtk::Window win;
    win.set_default_size(320, 800);
    win.add(sc);
    win.show_all();
    win.resize(320, 800);
    pump_ms(250);

    ed.select(vid);
    inspector.show_clip_tab();
    page_fits(inspector, "clip-video");
    inspector.show_effects_tab();
    page_fits(inspector, "effects");
    inspector.show_colour_tab();
    page_fits(inspector, "colour");

    ed.select(aid);
    inspector.show_clip_tab();
    page_fits(inspector, "clip-audio");

    ed.select(tid);
    inspector.show_text_tab();
    page_fits(inspector, "text");

    win.resize(310, 800);
    pump_ms(250);
    ed.select(vid);
    inspector.show_clip_tab();
    page_fits(inspector, "clip-video-310");
    inspector.show_effects_tab();
    page_fits(inspector, "effects-310");
    inspector.show_colour_tab();
    page_fits(inspector, "colour-310");
    ed.select(aid);
    inspector.show_clip_tab();
    page_fits(inspector, "clip-audio-310");
    ed.select(tid);
    inspector.show_text_tab();
    page_fits(inspector, "text-310");
    win.hide();

    for (auto size : {std::pair<int, int>{1440, 900}, {1280, 800}}) {
        WindowOptions opt;
        opt.no_recovery = true;
        MainWindow main(opt);
        main.set_default_size(size.first, size.second);
        main.show_all();
        main.resize(size.first, size.second);
        pump_ms(800);
        Gtk::Widget *insp = find_inspector(main);
        CHECK(insp);
        const int iw = insp ? insp->get_allocated_width() : 0;
        std::printf("window %dx%d inspector alloc=%d\n", size.first, size.second, iw);
        CHECK(iw >= 310);
        CHECK(main.get_allocated_width() == size.first);
        main.hide();
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
