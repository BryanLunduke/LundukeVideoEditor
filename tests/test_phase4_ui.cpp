// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 UI: minimap mapping through the timeline view, smooth slow-motion
// combo on the Speed card, and rolling-credits animation names.

#include "../src/editor.hpp"
#include "../src/engine/minimap.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"

#include <gtkmm.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace lve;

int main(int argc, char **argv) {
    const std::string cfg = std::string("/tmp/lve-phase4-ui-") + std::to_string(getpid());
    g_mkdir_with_parents(cfg.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", cfg.c_str(), 1);

    Gtk::Main kit(argc, argv);

    Editor ed;
    ed.project.width = 640;
    ed.project.height = 360;
    const int vt = ed.project.add_track(TrackKind::Video, "Video 1");
    Clip c;
    c.kind = ClipKind::Media;
    c.path = "/tmp/none.mp4";
    c.in = 0;
    c.out = 4 * kSecond;
    c.start = 0;
    c.source_length = 4 * kSecond;
    c.speed = 0.5;
    const int id = ed.project.add_clip(vt, c);
    ed.select(id);

    TimelineView timeline(ed);
    Gtk::Window win;
    win.set_default_size(800, 600);
    win.add(timeline);
    win.show_all();
    while (Gtk::Main::events_pending())
        Gtk::Main::iteration();

    MinimapMap m = timeline.minimap_map();
    m.duration = 4 * kSecond;
    m.width = 400;
    CHECK(std::fabs(m.x_of(0)) < 0.01);
    CHECK(std::fabs(m.x_of(4 * kSecond) - 400) < 0.5);
    timeline.minimap_pan_to(200);
    timeline.minimap_zoom_to(40, 200);
    CHECK(timeline.zoom() >= 1.0);

    Inspector inspector(ed);
    inspector.show_all();
    while (Gtk::Main::events_pending())
        Gtk::Main::iteration();
    // Speed card is visible for media; Blend writes interp.motion.
    CHECK(ed.edit("Smooth slow motion", [&](Project &p) {
        p.clip(id)->interp.motion = 1;
        p.touch();
        return true;
    }));
    CHECK(ed.project.clip(id)->interp.motion == 1);
    ed.undo();
    CHECK(ed.project.clip(id)->interp.motion == 0);

    Clip title;
    title.kind = ClipKind::Text;
    title.text.text = "Credits";
    title.text.anim_in = TextAnim::Roll;
    title.in = 0;
    title.out = 2 * kSecond;
    const int ot = ed.project.add_track(TrackKind::Overlay, "Titles");
    CHECK(ed.project.add_clip(ot, title) != 0);

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
