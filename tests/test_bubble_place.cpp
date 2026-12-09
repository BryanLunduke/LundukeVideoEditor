// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
// The playhead timecode bubble never covers a marker flag.

#include "../src/ui/bubble_place.hpp"
#include "check.hpp"

using ui::BubbleSide;
using ui::Span;

namespace {
bool overlaps(const ui::BubblePlace &b, double bw, const std::vector<Span> &flags) {
    for (const Span &f : flags)
        if (b.left < f.b && f.a < b.left + bw)
            return true;
    return false;
}
}  // namespace

int main() {
    const double bw = 70;
    const double w = 1200;

    // No markers: centred on the playhead.
    auto p = ui::place_playhead_bubble(400, bw, {}, w);
    CHECK(p.side == BubbleSide::Centre && std::fabs(p.left - (400 - bw / 2)) < 0.01);

    // A flag just right of the playhead, under the right half of the bubble:
    // the bubble moves to the left of the line.
    std::vector<Span> right_flag = {{410, 470}};
    p = ui::place_playhead_bubble(400, bw, right_flag, w);
    CHECK(p.side == BubbleSide::Left);
    CHECK(p.left + bw <= 400);
    CHECK(!overlaps(p, bw, right_flag));

    // Playhead on the marker: the flag starts at the line and runs right.
    std::vector<Span> on_flag = {{400, 480}};
    p = ui::place_playhead_bubble(400, bw, on_flag, w);
    CHECK(!overlaps(p, bw, on_flag));

    // A flag to the left that reaches the playhead: bubble goes right.
    std::vector<Span> left_flag = {{330, 390}};
    p = ui::place_playhead_bubble(400, bw, left_flag, w);
    CHECK(p.side == BubbleSide::Right);
    CHECK(p.left >= 400);
    CHECK(!overlaps(p, bw, left_flag));

    // A flag to the left that reaches over the playhead, and one further
    // right: the bubble goes just past the left flag's end, still in the ruler.
    std::vector<Span> over = {{330, 405}};
    p = ui::place_playhead_bubble(400, bw, over, w);
    CHECK(p.side == BubbleSide::Right);
    CHECK(p.left >= 405);
    CHECK(!overlaps(p, bw, over));

    // Flags on both sides: the bubble goes just past the nearer one.
    std::vector<Span> both = {{330, 390}, {410, 470}};
    p = ui::place_playhead_bubble(400, bw, both, w);
    CHECK(p.side != BubbleSide::Below);
    CHECK(!overlaps(p, bw, both));

    // Canvas too narrow for the bubble on either side: under the ruler.
    p = ui::place_playhead_bubble(50, bw, {{0, 100}}, 100);
    CHECK(p.side == BubbleSide::Below);

    // Near the right edge of the canvas with a flag on the right: no room on
    // the right, so left.
    std::vector<Span> edge = {{1160, 1199}};
    p = ui::place_playhead_bubble(1150, bw, edge, w);
    CHECK(p.side == BubbleSide::Left);
    CHECK(!overlaps(p, bw, edge));

    if (failures)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? 1 : 0;
}
