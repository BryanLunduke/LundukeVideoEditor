// SPDX-License-Identifier: GPL-3.0-or-later
// FW6: insert / overwrite (three-point editing) and replace clip.

#include "../src/engine/timeline.hpp"
#include "check.hpp"

using namespace lve;

namespace {

constexpr Micros S = kSecond;

Clip media(const std::string &name, Micros in, Micros out, Micros start, Micros length = 20 * S) {
    Clip c;
    c.path = "/m/" + name;
    c.name = name;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = length;
    return c;
}

const Clip *at(const Project &p, int track, Micros t) {
    for (const Clip &c : p.track(track)->clips)
        if (c.covers(t))
            return &c;
    return nullptr;
}

struct Setup {
    Project p;
    int v1, v2, a1, a2, va, vb, aa, ab, music;
};

Setup make() {
    Setup s;
    s.p.fps_num = 25;
    s.v1 = s.p.add_track(TrackKind::Video, "V1");
    s.v2 = s.p.add_track(TrackKind::Video, "V2");
    s.a1 = s.p.add_track(TrackKind::Audio, "A1");
    s.a2 = s.p.add_track(TrackKind::Audio, "Music");
    s.va = s.p.add_clip(s.v1, media("A", 0, 4 * S, 0));
    s.vb = s.p.add_clip(s.v1, media("B", 1 * S, 5 * S, 4 * S));
    s.aa = s.p.add_clip(s.a1, media("A", 0, 4 * S, 0));
    s.ab = s.p.add_clip(s.a1, media("B", 1 * S, 5 * S, 4 * S));
    s.music = s.p.add_clip(s.a2, media("Music", 0, 10 * S, 0));
    s.p.link(s.va, s.aa);
    s.p.link(s.vb, s.ab);
    s.p.add_marker(5 * S, "m");
    return s;
}

}  // namespace

int main() {
    const Clip src = media("S", 1 * S, 3 * S, 0);  // 2 s

    // Insert at 2 s on V1 + A1.
    {
        Setup s = make();
        Project &p = s.p;
        const int id = p.three_point(src, s.v1, s.a1, 2 * S, false);
        CHECK(id > 0);
        const Clip *n = p.clip(id);
        CHECK(n && n->start == 2 * S && n->in == 1 * S && n->out == 3 * S && n->path == "/m/S");
        const Clip *ns = at(p, s.a1, 2 * S);
        CHECK(ns && ns->path == "/m/S" && n && n->link == ns->id);
        // A is split: left 0..2, right 4..6 showing A's 2..4 s.
        const Clip *ar = at(p, s.v1, 4 * S);
        CHECK(ar && ar->name == "A" && ar->in == 2 * S && ar->start == 4 * S && ar->end() == 6 * S);
        const Clip *arr = at(p, s.a1, 4 * S);
        CHECK(ar && arr && ar->link == arr->id && arr->in == 2 * S);
        CHECK(p.clip(s.vb)->start == 6 * S && p.clip(s.ab)->start == 6 * S);
        // Sync lock: Music spans the insert point, so it splits and its
        // right half moves with everything else (2..4 s is a gap).
        CHECK(p.clip(s.music)->start == 0 && p.clip(s.music)->end() == 2 * S);
        const Clip *mr = at(p, s.a2, 4 * S);
        CHECK(mr && mr->name == "Music" && mr->start == 4 * S && mr->in == 2 * S && mr->end() == 12 * S);
        CHECK(at(p, s.a2, 3 * S) == nullptr);
        CHECK(p.markers.size() == 1 && p.markers[0].time == 7 * S);
        CHECK(p.validate().empty());
    }
    // Sync lock on every unlocked track: a linked overlay (V2 + Music)
    // spanning the insert splits as a pair, and the halves stay linked;
    // a locked track is left alone.
    {
        Setup s = make();
        Project &p = s.p;
        const int v3 = p.add_track(TrackKind::Video, "V3 locked");
        const int ov = p.add_clip(s.v2, media("Logo", 0, 6 * S, 1 * S));
        const int lk = p.add_clip(v3, media("Locked", 0, 8 * S, 0));
        p.track(v3)->locked = true;
        // Music is linked to the overlay for this case.
        p.link(ov, s.music);
        const int id = p.three_point(src, s.v1, s.a1, 2 * S, false);
        CHECK(id > 0);
        const Clip *ol = p.clip(ov);
        CHECK(ol && ol->start == 1 * S && ol->end() == 2 * S);
        const Clip *orr = at(p, s.v2, 4 * S);
        CHECK(orr && orr->name == "Logo" && orr->start == 4 * S && orr->in == 1 * S && orr->end() == 9 * S);
        const Clip *mr = at(p, s.a2, 4 * S);
        CHECK(orr && mr && orr->link == mr->id && mr->link == orr->id);
        CHECK(p.clip(lk)->start == 0 && p.clip(lk)->end() == 8 * S);  // locked: untouched
        CHECK(p.track(v3)->clips.size() == 1);
        // Every unlocked track moved by the same 2 s after the insert point.
        CHECK(p.clip(s.vb)->start == 6 * S);
        CHECK(p.validate().empty());
    }
    // A clip on a locked target can't take an insert.
    {
        Setup s = make();
        s.p.track(s.v1)->locked = true;
        CHECK(s.p.three_point(src, s.v1, s.a1, 2 * S, false) == 0);
    }
    // Insert at a cut (4 s): nothing split; B moves right.
    {
        Setup s = make();
        CHECK(s.p.three_point(src, s.v1, s.a1, 4 * S, false) > 0);
        CHECK(s.p.clip(s.va)->end() == 4 * S && s.p.clip(s.vb)->start == 6 * S && s.p.clip(s.vb)->in == 1 * S);
        CHECK(s.p.validate().empty());
    }
    // Overwrite 3..5 s on V1 only: A trimmed, B's head cut, sound untouched.
    {
        Setup s = make();
        Project &p = s.p;
        const int id = p.three_point(src, s.v1, 0, 3 * S, true);
        CHECK(id > 0);
        CHECK(p.clip(id)->start == 3 * S && p.clip(id)->end() == 5 * S);
        const Clip *a = at(p, s.v1, 1 * S), *b = at(p, s.v1, 6 * S);
        CHECK(a && a->name == "A" && a->end() == 3 * S);
        CHECK(b && b->name == "B" && b->start == 5 * S && b->in == 2 * S && b->end() == 8 * S);
        CHECK(p.clip(s.aa)->end() == 4 * S && p.clip(s.ab)->start == 4 * S);
        CHECK(p.markers[0].time == 5 * S);
        CHECK(p.validate().empty());
    }
    // Overwrite covering a whole clip removes it.
    {
        Setup s = make();
        Clip big = media("S", 0, 6 * S, 0);
        CHECK(s.p.three_point(big, s.v1, s.a1, 3 * S, true) > 0);
        CHECK(!s.p.clip(s.vb));  // 3..9 covers all of B (4..8)
        CHECK(s.p.validate().empty());
    }
    // Into an empty track past the end; picture only onto V2.
    {
        Setup s = make();
        CHECK(s.p.three_point(src, s.v2, 0, 20 * S, false) > 0);
        CHECK(s.p.validate().empty());
    }
    // Locked target: refused, nothing changed.
    {
        Setup s = make();
        s.p.track(s.v1)->locked = true;
        const auto rev = s.p.revision();
        CHECK(s.p.three_point(src, s.v1, s.a1, 2 * S, false) == 0);
        CHECK(s.p.revision() == rev);
        // Sound clip onto a picture track: refused.
        s.p.track(s.v1)->locked = false;
        CHECK(s.p.three_point(src, s.a1, 0, 2 * S, false) == 0);
    }

    // Replace clip: B (4..8, in 1 s) becomes C from 2 s, same place and
    // length; its sound follows; a keyframe stays on its timeline moment.
    {
        Setup s = make();
        Project &p = s.p;
        p.clip(s.vb)->set_key("opacity", 6 * S, 0.5, 1000);
        MediaItem c;
        c.path = "/m/C";
        c.name = "C";
        c.duration = 30 * S;
        c.has_audio = c.has_video = true;
        CHECK(p.replace_media(s.vb, c, 2 * S));
        const Clip *b = p.clip(s.vb), *bs = p.clip(s.ab);
        CHECK(b->path == "/m/C" && b->start == 4 * S && b->in == 2 * S && b->out == 6 * S);
        CHECK(bs->path == "/m/C" && bs->in == 2 * S && bs->link == s.vb);
        CHECK(b->keys.at("opacity").size() == 1 && b->key_to_timeline(b->keys.at("opacity")[0].t) == 6 * S);
        CHECK(p.media_item("/m/C"));
        // Too short: refused.
        MediaItem shortm = c;
        shortm.path = "/m/D";
        shortm.duration = 3 * S;
        const auto rev = p.revision();
        CHECK(!p.replace_media(s.vb, shortm, 0));
        CHECK(p.revision() == rev);
        // A silent file: the sound partner is unlinked and kept.
        MediaItem mute = c;
        mute.path = "/m/E";
        mute.has_audio = false;
        CHECK(p.replace_media(s.vb, mute, 0));
        CHECK(p.clip(s.vb)->link == 0 && p.clip(s.ab)->path == "/m/C");
        CHECK(p.validate().empty());
    }
    if (failures)
        std::fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
