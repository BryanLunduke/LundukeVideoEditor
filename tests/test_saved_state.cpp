// SPDX-License-Identifier: GPL-3.0-or-later
// Undo back to the saved state is clean again (review-1 U5).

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
    ed.mark_saved_for_test();
    CHECK(!ed.dirty());

    // One edit, then undo: clean. Redo: dirty again. Undo: clean.
    CHECK(ed.edit("Move", [&](Project &p) { return p.move(id, 2 * S); }));
    CHECK(ed.dirty());
    ed.undo();
    CHECK(!ed.dirty());
    ed.redo();
    CHECK(ed.dirty());
    ed.undo();
    CHECK(!ed.dirty());

    // Save after two edits; undo both and redo both lands on the saved state.
    CHECK(ed.edit("Move", [&](Project &p) { return p.move(id, 3 * S); }));
    CHECK(ed.edit("Trim", [&](Project &p) { return p.trim_out(id, 3 * S); }));
    ed.mark_saved_for_test();
    CHECK(!ed.dirty());
    ed.undo();
    CHECK(ed.dirty());
    ed.undo();
    CHECK(ed.dirty());
    ed.redo();
    CHECK(ed.dirty());
    ed.redo();
    CHECK(!ed.dirty());

    // A new edit after undoing away from the save: the saved state can't be
    // reached by redo any more, so it stays dirty.
    ed.undo();
    CHECK(ed.edit("Move", [&](Project &p) { return p.move(id, 5 * S); }));
    CHECK(ed.dirty());
    ed.undo();
    CHECK(ed.dirty());  // this is the state before the trim, not the saved one

    // A drag back and forth: undo the drag returns to saved.
    ed.mark_saved_for_test();
    ed.begin_drag("Move clip");
    ed.drag([&](Project &p) { return p.move(id, 7 * S); });
    ed.end_drag();
    CHECK(ed.dirty());
    ed.undo();
    CHECK(!ed.dirty());
    return failures ? 1 : 0;
}
