// SPDX-License-Identifier: GPL-3.0-or-later
// FW7: roll, slip and slide edits.

#include "../src/engine/timeline.hpp"
#include "check.hpp"

using namespace lve;

namespace {

Clip media(const std::string &name, Micros in, Micros out, Micros start, Micros length) {
    Clip c;
    c.kind = ClipKind::Media;
    c.path = "/x/" + name;
    c.name = name;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = length;
    return c;
}

constexpr Micros S = kSecond;

}  // namespace

int main() {
    // Three clips edge to edge on V1, linked sound on A1.
    Project p;
    p.fps_num = 25;
    const int v = p.add_track(TrackKind::Video, "V1");
    const int a = p.add_track(TrackKind::Audio, "A1");
    const int v1 = p.add_clip(v, media("a", 2 * S, 6 * S, 0, 10 * S));      // 0..4
    const int v2 = p.add_clip(v, media("b", 1 * S, 4 * S, 4 * S, 10 * S));  // 4..7
    const int v3 = p.add_clip(v, media("c", 0, 5 * S, 7 * S, 10 * S));      // 7..12
    const int a1 = p.add_clip(a, media("a", 2 * S, 6 * S, 0, 10 * S));
    const int a2 = p.add_clip(a, media("b", 1 * S, 4 * S, 4 * S, 10 * S));
    const int a3 = p.add_clip(a, media("c", 0, 5 * S, 7 * S, 10 * S));
    CHECK(p.link(v1, a1) && p.link(v2, a2) && p.link(v3, a3));
    CHECK(p.next_adjacent(v1) && p.next_adjacent(v1)->id == v2);
    CHECK(!p.next_adjacent(v3));

    // Roll the a|b cut 1 s later: a ends at 5 (out 7), b starts at 5 (in 2).
    {
        Project q = p;
        CHECK(q.roll(v1, S));
        CHECK(q.clip(v1)->out == 7 * S && q.clip(v1)->end() == 5 * S);
        CHECK(q.clip(v2)->in == 2 * S && q.clip(v2)->start == 5 * S && q.clip(v2)->end() == 7 * S);
        CHECK(q.clip(v3)->start == 7 * S);  // nothing else moved
        CHECK(q.clip(a1)->out == 7 * S && q.clip(a2)->start == 5 * S);  // sound rolled too
        CHECK(q.duration() == p.duration());
        // Earlier by 1 s: b shows 1 s more from the front of its media.
        Project r = p;
        CHECK(r.roll(v1, -S));
        CHECK(r.clip(v1)->end() == 3 * S && r.clip(v2)->in == 0 && r.clip(v2)->start == 3 * S);
        // Limits: b has only 1 s of media before its in point.
        Project x = p;
        CHECK(!x.roll(v1, -3 * S / 2));  // b's in would be -0.5 s
        CHECK(!x.roll(v1, 3 * S));       // b would be 0 long
        CHECK(!x.roll(v1, -4 * S));          // a would be 0 long
        CHECK(x.clip(v1)->out == 6 * S);     // unchanged after failures
        // No clip after: nothing to roll into.
        CHECK(!x.roll(v3, S));
        // Unlinked: only the picture rolls.
        Project u = p;
        CHECK(u.roll(v1, S, false));
        CHECK(u.clip(a1)->out == 6 * S && u.clip(v1)->out == 7 * S);
    }

    // Slip b 0.5 s later in its media: same place, length, neighbours.
    {
        Project q = p;
        q.clip(v2)->keys["opacity"].push_back(Key{2 * S, 0.5});
        CHECK(q.slip(v2, S / 2));
        CHECK(q.clip(v2)->in == 3 * S / 2 && q.clip(v2)->out == 9 * S / 2);
        CHECK(q.clip(v2)->start == 4 * S && q.clip(v2)->duration() == 3 * S);
        CHECK(q.clip(a2)->in == 3 * S / 2);
        CHECK(q.clip(v2)->keys["opacity"][0].t == 5 * S / 2);  // the key stays put on the timeline
        CHECK(q.clip(v1)->out == 6 * S && q.clip(v3)->in == 0);
        // b has 1 s before and 6 s after its media.
        Project x = p;
        CHECK(!x.slip(v2, -2 * S));
        CHECK(x.slip(v2, -S));
        CHECK(!x.slip(v2, 8 * S));  // out would be 11 s of 10
        Project y = p;
        CHECK(y.slip(v2, 6 * S));
        CHECK(y.clip(v2)->out == 10 * S);
    }

    // Slide b 0.5 s later: a gets longer, c shorter, b's content unchanged.
    {
        Project q = p;
        CHECK(q.slide(v2, S / 2));
        CHECK(q.clip(v2)->start == 9 * S / 2 && q.clip(v2)->in == S && q.clip(v2)->out == 4 * S);
        CHECK(q.clip(v1)->end() == 9 * S / 2 && q.clip(v1)->out == 13 * S / 2);
        CHECK(q.clip(v3)->start == 15 * S / 2 && q.clip(v3)->in == S / 2 && q.clip(v3)->end() == 12 * S);
        CHECK(q.clip(a2)->start == 9 * S / 2 && q.clip(a3)->in == S / 2);
        CHECK(q.duration() == p.duration());
        // Earlier: a shorter, c longer, but c has no media before 0.
        Project r = p;
        CHECK(!r.slide(v2, -S));
        CHECK(r.clip(v2)->start == 4 * S);
        // A clip with a gap before it slides into the gap.
        Project g = p;
        CHECK(g.slide(v2, S));
        Project h;
        h.fps_num = 25;
        const int t = h.add_track(TrackKind::Video, "V1");
        h.add_clip(t, media("a", 0, 2 * S, 0, 10 * S));
        const int m = h.add_clip(t, media("b", 0, 2 * S, 3 * S, 10 * S));
        CHECK(h.slide(m, -S));
        CHECK(h.clip(m)->start == 2 * S);
        // Now it meets a: sliding on shortens a instead.
        CHECK(h.slide(m, -S));
        CHECK(h.clip(m)->start == S && h.tracks[0].clips[0].out == S);
    }

    // Speed: roll through a 2x clip uses twice the source.
    {
        Project q;
        q.fps_num = 25;
        const int t = q.add_track(TrackKind::Video, "V1");
        Clip f = media("f", 0, 8 * S, 0, 20 * S);
        f.speed = 2.0;  // 4 s on the timeline
        const int i1 = q.add_clip(t, f);
        const int i2 = q.add_clip(t, media("g", 5 * S, 9 * S, 4 * S, 20 * S));
        CHECK(q.roll(i1, S));
        CHECK(q.clip(i1)->out == 10 * S && q.clip(i1)->end() == 5 * S);
        CHECK(q.clip(i2)->in == 6 * S && q.clip(i2)->start == 5 * S);
    }

    // A locked track refuses.
    {
        Project q = p;
        q.track(v)->locked = true;
        CHECK(!q.roll(v1, S) && !q.slip(v2, S) && !q.slide(v2, S));
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
