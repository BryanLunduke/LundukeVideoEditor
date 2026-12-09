// SPDX-License-Identifier: GPL-3.0-or-later
// The timeline model: linked moves and trims, unlink, split, overlap rules,
// and which layers are visible.

#include "../src/engine/timeline.hpp"

#include <cstdio>

using namespace lve;

static int failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                                  \
        }                                                                                \
    } while (0)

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
    CHECK(p.layer_key(7 * S) != p.layer_key(3 * S));
    p.track(v2)->hidden = true;
    CHECK(p.layers_at(7 * S).size() == 1);

    // Revision changes on edits (caches rebuild).
    const auto r = p.revision();
    p.move(pid, S);
    CHECK(p.revision() != r);
    (void)a2;
    return failures == 0 ? 0 : 1;
}
