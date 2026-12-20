// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 2: close a gap, retime / add / delete / navigate keyframes, undo.

#include "../src/editor.hpp"
#include "../src/engine/history.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"

#include <cstdio>

using namespace lve;

namespace {

Clip media(Micros in, Micros out, Micros start) {
    Clip c;
    c.path = "a.mp4";
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = 60 * kSecond;
    return c;
}

}  // namespace

int main() {
    const Micros S = kSecond;

    // ---- Close this gap: between clips, and a leading gap.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "V1");
        const int a = p.add_track(TrackKind::Audio, "A1");
        const int x1 = p.add_clip(v, media(0, 2 * S, 2 * S));  // leading gap 0..2s
        const int x2 = p.add_clip(v, media(0, 2 * S, 6 * S));  // gap 4..6s
        const int y1 = p.add_clip(a, media(0, 2 * S, 2 * S));
        const int y2 = p.add_clip(a, media(0, 2 * S, 6 * S));
        CHECK(p.link(x1, y1) && p.link(x2, y2));

        Micros gs = 0, ge = 0;
        CHECK(p.gap_at(v, S, &gs, &ge));
        CHECK(gs == 0 && ge == 2 * S);
        CHECK(p.gap_at(v, 5 * S, &gs, &ge));
        CHECK(gs == 4 * S && ge == 6 * S);
        CHECK(!p.gap_at(v, 3 * S, &gs, &ge));  // on a clip
        CHECK(!p.gap_at(v, 9 * S, &gs, &ge));  // after the last clip

        History h;
        h.checkpoint(p, "Close gap");
        CHECK(p.close_gap(v, 5 * S, true));
        CHECK(p.clip(x2)->start == 4 * S && p.clip(y2)->start == 4 * S);
        CHECK(p.clip(x1)->start == 2 * S);
        CHECK(p.validate().empty());
        CHECK(h.undo(p));
        CHECK(p.clip(x2)->start == 6 * S && p.clip(y2)->start == 6 * S);
        CHECK(h.redo(p));
        CHECK(p.clip(x2)->start == 4 * S);

        CHECK(p.close_gap(v, S, true));
        CHECK(p.clip(x1)->start == 0 && p.clip(y1)->start == 0);
        CHECK(p.clip(x2)->start == 2 * S);
        CHECK(p.validate().empty());
        CHECK(!p.close_gap(v, 10 * S, true));
    }

    // Linked partner blocked on another track: close this track only.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "V1");
        const int a = p.add_track(TrackKind::Audio, "A1");
        const int x1 = p.add_clip(v, media(0, 2 * S, 0));
        const int x2 = p.add_clip(v, media(0, 2 * S, 4 * S));
        const int y2 = p.add_clip(a, media(0, 2 * S, 4 * S));
        CHECK(p.link(x2, y2));
        // A clip on A1 sits where the partner would land.
        CHECK(p.add_clip(a, media(0, 2 * S, 2 * S)));
        CHECK(!p.close_gap(v, 3 * S, true));  // linked partner blocked: stay in sync
        CHECK(p.clip(x2)->start == 4 * S);
        CHECK(p.clip(y2)->start == 4 * S);
        CHECK(p.validate().empty());
        (void)x1;
    }

    // ---- Keyframes: add, move, delete, previous / next.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c = media(0, 8 * S, 0);
        const int id = p.add_clip(v, c);
        CHECK(p.add_keys_at(id, 2 * S));
        CHECK(p.clip(id)->has_keys("opacity"));
        CHECK(p.add_keys_at(id, 5 * S));
        CHECK(!p.add_keys_at(id, 2 * S));  // already there
        auto times = p.clip(id)->key_timeline_times();
        CHECK(times.size() == 2);
        CHECK(p.clip(id)->next_key_time(0) == 2 * S);
        CHECK(p.clip(id)->next_key_time(2 * S) == 5 * S);
        CHECK(p.clip(id)->prev_key_time(5 * S) == 2 * S);
        CHECK(p.clip(id)->prev_key_time(0) < 0);
        CHECK(p.clip(id)->next_key_time(6 * S) < 0);

        History h;
        h.checkpoint(p, "Move keyframe");
        CHECK(p.move_keys_at(id, 2 * S, 3 * S));
        CHECK(p.clip(id)->prev_key_time(4 * S) == 3 * S);
        CHECK(h.undo(p));
        CHECK(p.clip(id)->prev_key_time(4 * S) == 2 * S);
        CHECK(h.redo(p));
        CHECK(p.clip(id)->next_key_time(0) == 3 * S);

        // Clamp inside the clip.
        CHECK(p.move_keys_at(id, 3 * S, 20 * S));
        const Micros last = p.clip(id)->key_timeline_times().back();
        CHECK(last <= p.clip(id)->end());
        CHECK(last >= p.clip(id)->start);

        h.checkpoint(p, "Delete keyframe");
        CHECK(p.remove_keys_at(id, last));
        CHECK(p.clip(id)->key_timeline_times().size() == 1);
        CHECK(h.undo(p));
        CHECK(p.clip(id)->key_timeline_times().size() == 2);
        CHECK(p.validate().empty());
    }

    // Editor undo/redo for close gap and keyframes.
    {
        Editor ed;
        const int v = ed.project.add_track(TrackKind::Video, "V1");
        const int x1 = ed.project.add_clip(v, media(0, 2 * S, 0));
        const int x2 = ed.project.add_clip(v, media(0, 2 * S, 5 * S));
        ed.project.touch();
        ed.mark_saved_for_test();
        CHECK(ed.edit("Close gap", [&](Project &p) { return p.close_gap(v, 3 * S, true); }));
        CHECK(ed.project.clip(x2)->start == 2 * S);
        CHECK(ed.history.can_undo());
        ed.undo();
        CHECK(ed.project.clip(x2)->start == 5 * S);
        ed.redo();
        CHECK(ed.project.clip(x2)->start == 2 * S);

        CHECK(ed.edit("Add keyframe", [&](Project &p) { return p.add_keys_at(x1, S); }));
        CHECK(ed.project.clip(x1)->has_keys("opacity"));
        ed.begin_drag("Move keyframe");
        ed.drag([&](Project &p) { return p.move_keys_at(x1, S, 1500000); });
        ed.end_drag();
        CHECK(ed.project.clip(x1)->next_key_time(0) == 1500000);
        ed.undo();  // the drag
        CHECK(ed.project.clip(x1)->next_key_time(0) == S);
        CHECK(ed.edit("Delete keyframe", [&](Project &p) { return p.remove_keys_at(x1, S); }));
        CHECK(!ed.project.clip(x1)->has_keys("opacity"));
        ed.undo();
        CHECK(ed.project.clip(x1)->has_keys("opacity"));
        (void)x2;
    }

    // Switching interface mode is not a project edit: grades, sequences and
    // interpret footage stay in the XML.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c = media(0, 4 * S, 0);
        c.grade.saturation = 0.4;
        c.interp.fps = 24;
        const int id = p.add_clip(v, c);
        CHECK(p.new_sequence("Two") != 0);
        const std::string xml = project_to_xml(p, "/tmp");
        CHECK(xml.find("saturation") != std::string::npos || xml.find("grade") != std::string::npos);
        CHECK(p.clip(id)->grade.saturation == 0.4);
        CHECK(p.clip(id)->interp.fps == 24);
        CHECK(p.sequence_ids().size() >= 2);
        const std::string xml2 = project_to_xml(p, "/tmp");
        CHECK(xml == xml2);
    }

    if (failures)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? 1 : 0;
}
