// SPDX-License-Identifier: GPL-3.0-or-later
// Undo and redo by snapshots.

#include "../src/engine/history.hpp"
#include "check.hpp"

using namespace lve;

int main() {
    const Micros S = kSecond;
    Project p;
    const int v = p.add_track(TrackKind::Video, "V1");
    History h(5);
    CHECK(!h.can_undo() && !h.can_redo());

    Clip c;
    c.path = "a.mp4";
    c.out = 4 * S;
    h.checkpoint(p, "Add");
    const int id = p.add_clip(v, c);
    h.checkpoint(p, "Move");
    p.move(id, 2 * S);
    CHECK(h.undo_label() == "Move");

    CHECK(h.undo(p));
    CHECK(p.clip(id) && p.clip(id)->start == 0);
    CHECK(h.can_redo() && h.redo_label() == "Move");
    CHECK(h.undo(p));
    CHECK(!p.clip(id));
    CHECK(!h.undo(p));  // nothing left
    CHECK(h.redo(p));
    CHECK(p.clip(id) && p.clip(id)->start == 0);
    CHECK(h.redo(p));
    CHECK(p.clip(id)->start == 2 * S);
    CHECK(!h.redo(p));

    // A new edit clears redo.
    CHECK(h.undo(p));
    h.checkpoint(p, "Trim");
    p.trim_out(id, 3 * S);
    CHECK(!h.can_redo());

    // Restored projects get a fresh revision, never one seen before.
    const auto before = p.revision();
    CHECK(h.undo(p));
    CHECK(p.revision() != before);

    // discard_last drops a checkpoint for an edit that did nothing.
    const auto n = h.undo_size();
    h.checkpoint(p, "Nothing");
    h.discard_last();
    CHECK(h.undo_size() == n);

    // The limit keeps the newest steps.
    History small(3);
    Project q;
    q.add_track(TrackKind::Video, "V");
    for (int i = 0; i < 10; ++i) {
        small.checkpoint(q, "m" + std::to_string(i));
        q.markers.push_back({Micros(i) * S, ""});
    }
    CHECK(small.undo_size() == 3 && small.undo_label() == "m9");
    int undone = 0;
    while (small.undo(q))
        ++undone;
    CHECK(undone == 3 && q.markers.size() == 7);

    h.clear();
    CHECK(!h.can_undo() && !h.can_redo());
    return failures == 0 ? 0 : 1;
}
