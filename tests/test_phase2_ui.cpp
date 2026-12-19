// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 2 UI: Simple/Advanced persistence, non-destructive toggle, timeline
// keyframe add/delete/navigation.

#include "../src/editor.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"

#include <gtkmm.h>

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace lve;

int main(int argc, char **argv) {
    // Isolated settings so the real user file is untouched.
    const std::string cfg = std::string("/tmp/lve-phase2-ui-") + std::to_string(getpid());
    g_mkdir_with_parents(cfg.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", cfg.c_str(), 1);

    Gtk::Main kit(argc, argv);

    CHECK(!simple_interface());  // default Advanced
    set_simple_interface(true);
    CHECK(simple_interface());
    CHECK(app_settings::get_string("interface_mode", "") == "simple");
    set_simple_interface(false);
    CHECK(!simple_interface());
    CHECK(app_settings::get_string("interface_mode", "") == "advanced");

    Editor ed;
    const Micros S = kSecond;
    const int v = ed.project.add_track(TrackKind::Video, "V1");
    Clip c;
    c.path = "a.mp4";
    c.out = 6 * S;
    c.source_length = 6 * S;
    c.grade.saturation = 0.5;
    c.interp.field = 2;
    const int id = ed.project.add_clip(v, c);
    CHECK(ed.project.new_sequence("Nested look") != 0);
    ed.project.touch();
    const std::string before = project_to_xml(ed.project, "/tmp");
    const auto rev = ed.project.revision();

    Inspector inspector(ed);
    inspector.set_simple_mode(true);
    CHECK(inspector.simple_mode());
    inspector.set_simple_mode(false);
    CHECK(!inspector.simple_mode());
    CHECK(ed.project.revision() == rev);
    CHECK(project_to_xml(ed.project, "/tmp") == before);
    CHECK(ed.project.clip(id) && ed.project.clip(id)->grade.saturation == 0.5);
    CHECK(ed.project.clip(id)->interp.field == 2);
    CHECK(ed.project.sequence_ids().size() >= 2);

    TimelineView timeline(ed);
    ed.select(id);
    CHECK(timeline.add_key_at(id, 2 * S));
    CHECK(ed.project.clip(id)->has_keys("opacity"));
    CHECK(timeline.add_key_at(id, 4 * S));
    ed.set_playhead(0);
    CHECK(timeline.jump_key(1));
    CHECK(ed.playhead() == 2 * S);
    CHECK(timeline.has_key_selection());
    CHECK(timeline.jump_key(1));
    CHECK(ed.playhead() == 4 * S);
    CHECK(timeline.jump_key(-1));
    CHECK(ed.playhead() == 2 * S);
    CHECK(!timeline.jump_key(-1));

    CHECK(ed.history.can_undo());
    CHECK(timeline.delete_selected_key());
    CHECK(ed.project.clip(id)->key_timeline_times().size() == 1);
    ed.undo();
    CHECK(ed.project.clip(id)->key_timeline_times().size() == 2);

    // Drag the key as one undo step.
    ed.begin_drag("Move keyframe");
    ed.drag([&](Project &p) { return p.move_keys_at(id, 2 * S, 3 * S); });
    ed.end_drag();
    CHECK(ed.project.clip(id)->prev_key_time(3500000) == 3 * S);
    ed.undo();
    CHECK(ed.project.clip(id)->prev_key_time(3500000) == 2 * S);

    if (failures)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? 1 : 0;
}
