// SPDX-License-Identifier: GPL-3.0-or-later
// Copy, cut, paste and duplicate, and moving or deleting several clips at
// once (multi-select).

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
    c.source_length = 60 * kSecond;
    return c;
}

int main() {
    const Micros S = kSecond;
    Project p;
    const int v1 = p.add_track(TrackKind::Video, "Video 1");
    const int t1 = p.add_track(TrackKind::Overlay, "Titles 1");
    const int a1 = p.add_track(TrackKind::Audio, "Audio 1");

    Clip vc = media(0, 4 * S, 0);
    vc.effects.push_back({"bw", true, {}});
    const int v = p.add_clip(v1, vc);
    const int a = p.add_clip(a1, media(0, 4 * S, 0));
    CHECK(p.link(v, a));
    Clip title;
    title.kind = ClipKind::Text;
    title.in = 0;
    title.out = 2 * S;
    title.start = 1 * S;
    title.text.text = "Hello";
    const int t = p.add_clip(t1, title);
    CHECK(v && a && t);

    // Copy the video clip: its linked audio and effects come along.
    ClipBundle b = p.copy_clips({v}, true);
    CHECK(b.items.size() == 2);
    CHECK(b.origin == 0 && b.end == 4 * S);
    // Paste at 10 s: back on the same tracks, linked to each other.
    auto made = p.paste(b, 10 * S);
    CHECK(made.size() == 2);
    const Clip *pv = nullptr, *pa = nullptr;
    for (int id : made) {
        const Clip *c = p.clip(id);
        if (p.track_of(id)->kind == TrackKind::Audio)
            pa = c;
        else
            pv = c;
    }
    CHECK(pv && pa);
    CHECK(p.track_of(pv->id)->id == v1 && p.track_of(pa->id)->id == a1);
    CHECK(pv->start == 10 * S && pa->start == 10 * S);
    CHECK(pv->link == pa->id && pa->link == pv->id);
    CHECK(pv->effects.size() == 1 && pv->effects[0].type == "bw");
    CHECK(pv->id != v && pa->id != a);
    CHECK(p.validate().empty());

    // Paste over busy tracks: a new video and audio track appear.
    const std::size_t tracks_before = p.tracks.size();
    made = p.paste(b, 1 * S);
    CHECK(made.size() == 2);
    CHECK(p.tracks.size() == tracks_before + 2);
    CHECK(p.count_tracks(TrackKind::Video) == 2 && p.count_tracks(TrackKind::Audio) == 2);
    // The new video track sits under the overlay track.
    CHECK(p.tracks[1].kind == TrackKind::Video);
    CHECK(p.validate().empty());

    // Copy without links: only the clip itself.
    ClipBundle solo = p.copy_clips({v}, false);
    CHECK(solo.items.size() == 1);
    made = p.paste(solo, 20 * S);
    CHECK(made.size() == 1 && p.clip(made[0])->link == 0);

    // Duplicate (paste right after the copy's end) of the title.
    ClipBundle tb = p.copy_clips({t}, true);
    made = p.paste(tb, tb.end);
    CHECK(made.size() == 1);
    CHECK(p.clip(made[0])->start == 3 * S && p.clip(made[0])->text.text == "Hello");
    CHECK(p.track_of(made[0])->id == t1);

    // Full tracks: a fifth video track cannot be made, so the paste fails
    // and nothing changes.
    Project q;
    std::vector<int> vt;
    for (int i = 0; i < Project::kMaxVideoTracks; ++i)
        vt.push_back(q.add_track(TrackKind::Video, "V"));
    for (int id : vt)
        CHECK(q.add_clip(id, media(0, 5 * S, 0)));
    ClipBundle qb = q.copy_clips({q.tracks[0].clips[0].id});
    const auto rev = q.revision();
    CHECK(q.paste(qb, 2 * S).empty());
    CHECK(q.revision() == rev);

    // Move several clips at once, keeping their spacing; refused as a whole
    // if any of them would overlap or start before 0.
    Project m;
    const int mv = m.add_track(TrackKind::Video, "V");
    const int ma = m.add_track(TrackKind::Audio, "A");
    const int c1 = m.add_clip(mv, media(0, 2 * S, 0));
    const int c2 = m.add_clip(mv, media(0, 2 * S, 3 * S));
    const int c3 = m.add_clip(mv, media(0, 2 * S, 8 * S));
    const int c1a = m.add_clip(ma, media(0, 2 * S, 0));
    CHECK(m.link(c1, c1a));
    CHECK(m.move_many({c1, c2}, 1 * S));
    CHECK(m.clip(c1)->start == 1 * S && m.clip(c2)->start == 4 * S && m.clip(c1a)->start == 1 * S);
    CHECK(!m.move_many({c1, c2}, 3 * S));  // c2 would hit c3
    CHECK(m.clip(c1)->start == 1 * S && m.clip(c2)->start == 4 * S);
    CHECK(!m.move_many({c1, c2}, -2 * S));  // c1 before 0
    CHECK(m.move_many({c1, c2, c3}, 5 * S));
    CHECK(m.clip(c3)->start == 13 * S);

    // Delete several; ripple closes each gap.
    Project r;
    const int rv = r.add_track(TrackKind::Video, "V");
    const int r1 = r.add_clip(rv, media(0, 2 * S, 0));
    const int r2 = r.add_clip(rv, media(0, 2 * S, 2 * S));
    const int r3 = r.add_clip(rv, media(0, 2 * S, 4 * S));
    const int r4 = r.add_clip(rv, media(0, 2 * S, 6 * S));
    CHECK(r.remove_many({r2, r3}, true, true) == 2);
    CHECK(r.clip(r1) && !r.clip(r2) && !r.clip(r3));
    CHECK(r.clip(r4)->start == 2 * S);
    CHECK(r.validate().empty());

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
