// SPDX-License-Identifier: GPL-3.0-or-later
// The timeline model: linked moves and trims, unlink, split, overlap rules,
// and which layers are visible.

#include "../src/engine/timeline.hpp"
#include "check.hpp"

#include <algorithm>
#include <cstdio>

using namespace lve;

static Clip media(Micros in, Micros out, Micros start) {
    Clip c;
    c.path = "x.mp4";
    c.in = in;
    c.out = out;
    c.start = start;
    return c;
}

int main() {
    const Micros S = kSecond;
    Project p;
    const int v1 = p.add_track(TrackKind::Video, "V1");
    const int v2 = p.add_track(TrackKind::Video, "V2");
    const int a1 = p.add_track(TrackKind::Audio, "A1");
    const int a2 = p.add_track(TrackKind::Audio, "A2");
    CHECK(p.tracks.size() == 4);

    const int v = p.add_clip(v1, media(2 * S, 12 * S, 0));
    const int a = p.add_clip(a1, media(2 * S, 12 * S, 0));
    CHECK(v && a);
    CHECK(p.link(v, a));
    CHECK(p.duration() == 10 * S);

    // Overlap is refused.
    CHECK(p.add_clip(v1, media(0, 5 * S, 5 * S)) == 0);
    const int v_next = p.add_clip(v1, media(0, 5 * S, 10 * S));
    CHECK(v_next != 0);

    // A linked move moves both, and fails as a pair.
    CHECK(p.move(v, 0) );
    CHECK(!p.move(v, 1 * S));  // would hit v_next on V1
    CHECK(p.clip(v)->start == 0 && p.clip(a)->start == 0);
    CHECK(!p.move(a, -1 * S));  // before 0

    // Linked trims trim both.
    CHECK(p.trim_in(v, 3 * S));
    CHECK(p.clip(v)->in == 3 * S && p.clip(a)->in == 3 * S);
    CHECK(p.clip(v)->start == 1 * S && p.clip(a)->start == 1 * S);
    CHECK(p.clip(v)->end() == 10 * S);

    // Unlink, then trim audio alone (a J-cut: audio starts 1 s early).
    p.unlink(a);
    CHECK(p.clip(v)->link == 0 && p.clip(a)->link == 0);
    CHECK(p.trim_in(a, 2 * S));
    CHECK(p.clip(a)->start == 0 && p.clip(v)->start == 1 * S);
    CHECK(p.clip(v)->in == 3 * S);
    // And move audio alone.
    CHECK(p.move(a, 2 * S));
    CHECK(p.clip(a)->start == 2 * S && p.clip(v)->start == 1 * S);
    CHECK(p.move(a, -2 * S));

    // Relink and split: both halves split, right halves linked.
    CHECK(p.link(v, a));
    CHECK(p.trim_in(a, 3 * S));  // linked: moves v too
    CHECK(p.clip(v)->in == 4 * S && p.clip(v)->start == 2 * S);
    CHECK(p.trim_in(v, 3 * S));
    const int right = p.split(v, 5 * S);
    CHECK(right != 0);
    CHECK(p.clip(v)->end() == 5 * S);
    CHECK(p.clip(right)->start == 5 * S && p.clip(right)->in == 7 * S);
    const int right_a = p.clip(right)->link;
    CHECK(right_a != 0 && p.clip(right_a)->link == right);
    CHECK(p.clip(right_a)->start == 5 * S);
    CHECK(p.clip(a)->link == v);

    // Layers: bottom to top, audio never.
    Clip pip = media(0, 4 * S, 6 * S);
    pip.fit = false;
    const int pid = p.add_clip(v2, pip);
    CHECK(pid != 0);
    auto layers = p.layers_at(7 * S);
    CHECK(layers.size() == 2 && layers[0].clip->id == right && layers[1].clip->id == pid);
    CHECK(p.layers_at(3 * S).size() == 1);
    p.track(v2)->hidden = true;
    CHECK(p.layers_at(7 * S).size() == 1);

    // Revision changes on edits (caches rebuild).
    const auto r = p.revision();
    p.move(pid, S);
    CHECK(p.revision() != r);
    (void)a2;
    CHECK(p.validate().empty());

    // ---- A fresh project for ripple edits, crossfades, locks, solo.
    {
        Project q;
        const int qv = q.add_track(TrackKind::Video, "V1");
        const int qa = q.add_track(TrackKind::Audio, "A1");
        const int qm = q.add_track(TrackKind::Audio, "Music");
        Clip c1 = media(0, 4 * S, 0), c2 = media(0, 4 * S, 4 * S), c3 = media(0, 4 * S, 8 * S);
        c1.source_length = c2.source_length = c3.source_length = 20 * S;
        const int x1 = q.add_clip(qv, c1), x2 = q.add_clip(qv, c2), x3 = q.add_clip(qv, c3);
        const int y1 = q.add_clip(qa, c1), y2 = q.add_clip(qa, c2), y3 = q.add_clip(qa, c3);
        CHECK(q.link(x1, y1) && q.link(x2, y2) && q.link(x3, y3));
        const int music = q.add_clip(qm, media(0, 30 * S, 0));
        CHECK(music);

        // Ripple delete closes the gap on the clip's tracks (and partners').
        bool rippled = false;
        CHECK(q.remove(x2, true, true, &rippled));
        CHECK(rippled);
        CHECK(!q.clip(x2) && !q.clip(y2));
        CHECK(q.clip(x3)->start == 4 * S && q.clip(y3)->start == 4 * S);
        CHECK(q.clip(music)->start == 0);  // other tracks stay
        CHECK(q.validate().empty());

        // Plain delete leaves the gap.
        Project r = q;
        CHECK(r.remove(x1, true, false));
        CHECK(r.clip(x3)->start == 4 * S);

        // Trim out with ripple moves later clips.
        CHECK(q.trim_out(x1, 3 * S, true, true));
        CHECK(q.clip(x1)->end() == 3 * S && q.clip(y1)->end() == 3 * S);
        CHECK(q.clip(x3)->start == 3 * S && q.clip(y3)->start == 3 * S);
        // Trim past the source length fails.
        CHECK(!q.trim_out(x1, 25 * S));
        CHECK(q.validate().empty());

        // Crossfade needs an adjacent previous clip; clamped to the shorter.
        CHECK(q.previous_adjacent(x3) && q.previous_adjacent(x3)->id == x1);
        CHECK(q.set_transition(x3, S) == S);
        CHECK(q.clip(x3)->transition == S && q.clip(y3)->transition == S);
        CHECK(q.set_transition(x3, 60 * S) <= 4 * S);
        CHECK(q.set_transition(x1, S) < 0);  // nothing before it
        CHECK(q.set_transition(x3, 0) == 0 && q.clip(x3)->transition == 0);
        // During a crossfade the outgoing clip is drawn under the incoming.
        CHECK(q.set_transition(x3, S) == S);
        auto ls = q.layers_at(3 * S + S / 2);
        CHECK(ls.size() == 2 && ls[0].outgoing && ls[0].clip->id == x1 && ls[1].clip->id == x3);
        const double alpha = q.layer_state(ls[1], 3 * S + S / 2).alpha;
        CHECK(alpha > 0.3 && alpha < 0.7);

        // Split all splits every unlocked clip under the time.
        Project sa = q;
        sa.track(qm)->locked = true;
        CHECK(sa.split_all(5 * S) == 2);  // x3 and y3, not the locked music
        CHECK(sa.validate().empty());

        // Locked tracks refuse edits.
        q.track(qm)->locked = true;
        CHECK(!q.editable(music));
        CHECK(!q.move(music, S));
        CHECK(!q.remove(music));
        CHECK(q.add_clip(qm, media(0, S, 40 * S)) == 0);
        q.track(qm)->locked = false;

        // Detach audio: unlinked, moved to a free audio track.
        const int det = q.detach_audio(x1);
        CHECK(det != 0 && q.clip(x1)->link == 0 && q.clip(det)->link == 0);
        CHECK(q.track_of(det)->kind == TrackKind::Audio);
        CHECK(q.validate().empty());

        // Solo: only soloed audio tracks are heard; mute always wins.
        q.track(qm)->solo = true;
        CHECK(q.audible(*q.track(qm)) && !q.audible(*q.track(qa)));
        q.track(qm)->muted = true;
        CHECK(!q.audible(*q.track(qm)));

        // Markers are sorted and removable; snap points include them.
        q.add_marker(7 * S, "b");
        q.add_marker(2 * S, "a");
        CHECK(q.markers.size() == 2 && q.markers[0].time == 2 * S);
        auto pts = q.snap_points({});
        CHECK(std::find(pts.begin(), pts.end(), 7 * S) != pts.end());
        CHECK(q.remove_marker_near(7 * S + 1000, 20000));
        CHECK(q.markers.size() == 1);

        // move_to: another track of the same kind only.
        const int qv2 = q.add_track(TrackKind::Video, "V2");
        CHECK(!q.move_to(x3, qa, 0));
        CHECK(q.move_to(x3, qv2, 10 * S, false));
        CHECK(q.track_of(x3)->id == qv2 && q.clip(x3)->start == 10 * S);
        CHECK(q.validate().empty());

        // Revisions are process-wide: a copy and the original diverge.
        Project copy = q;
        copy.touch();
        q.touch();
        CHECK(copy.revision() != q.revision());
    }

    // Frame maths at 29.97.
    {
        Project f;
        f.fps_num = 30000;
        f.fps_den = 1001;
        CHECK(f.frame_at(f.frame_time(1234)) == 1234);
        CHECK(f.frame_floor(f.frame_time(10) + 1) == f.frame_time(10));
    }
    return failures == 0 ? 0 : 1;
}
