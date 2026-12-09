// SPDX-License-Identifier: GPL-3.0-or-later
// Switching sequences is not an undo step; undo and redo stay on the
// sequence showing; a saved project stays saved.

#include "../src/editor.hpp"
#include "check.hpp"

#include <cstdio>

using namespace lve;

int main() {
    Editor ed;
    const Micros S = kSecond;
    const int v = ed.project.add_track(TrackKind::Video, "V1");
    Clip c;
    c.path = "a.mp4";
    c.out = 4 * S;
    const int a = ed.project.add_clip(v, c);
    ed.project.touch();
    ed.mark_saved_for_test();

    int s2 = 0;
    CHECK(ed.edit("New sequence", [&](Project &p) { return (s2 = p.new_sequence("Two")) != 0; }));
    CHECK(ed.history.undo_size() == 1);
    ed.mark_saved_for_test();

    // Switch: no undo step, still saved.
    CHECK(ed.switch_sequence(s2));
    CHECK(ed.project.sequence_id == s2);
    CHECK(ed.history.undo_size() == 1);
    CHECK(!ed.dirty());

    // An edit in sequence 2.
    const int v2 = ed.project.tracks.empty() ? 0 : ed.project.tracks.front().id;
    CHECK(v2 != 0);
    int b = 0;
    CHECK(ed.edit("Add", [&](Project &p) { Clip d = c; return (b = p.add_clip(v2, d)) != 0; }));
    CHECK(ed.history.undo_size() == 2);

    // Back to sequence 1, then undo: the clip in sequence 2 goes, and the
    // timeline stays on sequence 1.
    CHECK(ed.switch_sequence(1));
    CHECK(ed.history.undo_size() == 2);
    CHECK(ed.project.clip(a) != nullptr);
    ed.undo();
    CHECK(ed.project.sequence_id == 1);
    CHECK(ed.project.clip(a) != nullptr);
    {
        const Project q = ed.project.with_sequence_open(s2);
        CHECK(q.clip(b) == nullptr);
    }
    // Redo puts it back, still on sequence 1.
    ed.redo();
    CHECK(ed.project.sequence_id == 1);
    {
        const Project q = ed.project.with_sequence_open(s2);
        CHECK(q.clip(b) != nullptr);
    }
    // Undo all the way: "New sequence" undone while on sequence 1.
    ed.undo();
    ed.undo();
    CHECK(ed.project.sequence_id == 1);
    CHECK(ed.project.sequences.empty());
    CHECK(!ed.history.can_undo());
    // Undo of "New sequence" while showing it: back to the one that exists.
    CHECK(ed.edit("New sequence", [&](Project &p) { return (s2 = p.new_sequence("Two")) != 0; }));
    CHECK(ed.switch_sequence(s2));
    ed.undo();
    CHECK(ed.project.sequence_id == 1);
    CHECK(ed.project.clip(a) != nullptr);
    // A sequence that doesn't exist.
    CHECK(!ed.switch_sequence(99));
    if (failures)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? 1 : 0;
}
