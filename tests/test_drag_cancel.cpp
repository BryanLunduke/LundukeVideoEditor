// SPDX-License-Identifier: GPL-3.0-or-later
// Esc during a drag puts the project back and adds no undo step.

#include "../src/editor.hpp"
#include "check.hpp"

using namespace lve;

int main() {
    Editor ed;
    const Micros S = kSecond;
    const int v = ed.project.add_track(TrackKind::Video, "V1");
    Clip c;
    c.path = "a.mp4";
    c.out = 4 * S;
    const int id = ed.project.add_clip(v, c);
    ed.project.touch();
    // Set the project up directly (not an edit), then call it saved.
    ed.mark_saved_for_test();
    CHECK(!ed.dirty());

    // A drag that moves the clip, then Esc.
    ed.begin_drag("Move clip");
    ed.drag([&](Project &p) { return p.move(id, 3 * S); });
    CHECK(ed.project.clip(id)->start == 3 * S);
    CHECK(ed.dragging());
    CHECK(ed.cancel_drag());
    CHECK(ed.project.clip(id)->start == 0);
    CHECK(!ed.dragging());
    CHECK(!ed.history.can_undo());
    CHECK(!ed.dirty());  // back to the saved state

    // Still holding the button: more motion does nothing.
    ed.drag([&](Project &p) { return p.move(id, 5 * S); });
    ed.edit("Slider", [&](Project &p) { return p.move(id, 6 * S); });
    CHECK(ed.project.clip(id)->start == 0);
    CHECK(!ed.history.can_undo());

    // Letting go ends the cancelled gesture; a later drag is one undo step.
    ed.end_drag();
    ed.begin_drag("Move clip");
    ed.drag([&](Project &p) { return p.move(id, 2 * S); });
    ed.end_drag();
    CHECK(ed.project.clip(id)->start == 2 * S);
    CHECK(ed.history.can_undo());
    ed.undo();
    CHECK(ed.project.clip(id)->start == 0);

    // Esc with no drag does nothing here (the window uses it for Select None).
    CHECK(!ed.cancel_drag());

    if (failures)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? 1 : 0;
}
