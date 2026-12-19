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

    // Review-1 M2: a byte budget. Steps of a project with 50 clips; a budget
    // of about 4 steps keeps the newest 4 (count limit far away).
    {
        Project big;
        const int bv = big.add_track(TrackKind::Video, "V1");
        for (int i = 0; i < 50; ++i) {
            Clip bc;
            bc.path = "/some/long/path/to/a/media/file-number-" + std::to_string(i) + ".mp4";
            bc.name = "file-number-" + std::to_string(i);
            bc.out = S;
            bc.start = Micros(i) * S;
            big.add_clip(bv, bc);
        }
        const Project snap = big;  // a snapshot copy, as History keeps
        const std::size_t one = approx_bytes(snap);
        CHECK(one > 50 * sizeof(Clip));
        History budget(300, one * 4 + one / 2);
        for (int i = 0; i < 20; ++i) {
            budget.checkpoint(big, "b" + std::to_string(i));
            big.markers.push_back({Micros(i) * S, ""});
        }
        // Round 2 shares unchanged tracks, so more marker-only steps fit
        // than a full-project copy would; the newest step is still kept.
        CHECK(budget.undo_size() >= 4);
        CHECK(budget.undo_label() == "b19");
        CHECK(budget.bytes() <= one * 4 + one / 2 + 4096);
        // Undo and redo move snapshots across without losing count.
        CHECK(budget.undo(big) && budget.undo(big));
        CHECK(budget.undo_size() == 2 && budget.redo_size() == 2);
        // A tiny budget still keeps the newest step.
        History tiny(300, 1);
        tiny.checkpoint(big, "x");
        tiny.checkpoint(big, "y");
        CHECK(tiny.undo_size() == 1 && tiny.undo_label() == "y");
        tiny.clear();
        CHECK(tiny.bytes() == 0);
    }

    h.clear();
    CHECK(!h.can_undo() && !h.can_redo());
    return failures == 0 ? 0 : 1;
}
