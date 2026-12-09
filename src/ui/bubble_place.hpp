// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Where the playhead's timecode bubble goes in the ruler, so it never covers
// a marker flag. Pure geometry, so it can be tested without a window.

#include <algorithm>
#include <vector>

namespace ui {

struct Span {
    double a = 0, b = 0;  // left and right edge, px
};

enum class BubbleSide {
    Centre,  // centred on the playhead (the usual place)
    Right,   // just right of the playhead line
    Left,    // just left of the playhead line
    Below,   // under the ruler, centred: flags fill both sides
};

struct BubblePlace {
    double left = 0;
    BubbleSide side = BubbleSide::Centre;
};

// PX: playhead line. BW: bubble width. FLAGS: marker flags in the ruler
// (they start at their marker and run to the right). W: canvas width.
inline BubblePlace place_playhead_bubble(double px, double bw, const std::vector<Span> &flags, double w) {
    const double gap = 3;
    auto hits = [&](double left, double right) {
        for (const Span &f : flags)
            if (left < f.b + gap && f.a - gap < right)
                return true;
        return false;
    };
    const double centre = px - bw / 2;
    if (!hits(centre, centre + bw))
        return {centre, BubbleSide::Centre};
    const double right = px + gap;
    if (right + bw <= w - 2 && !hits(right, right + bw))
        return {right, BubbleSide::Right};
    const double left = px - gap - bw;
    if (left >= 2 && !hits(left, left + bw))
        return {left, BubbleSide::Left};
    // Both sides are taken: drop the bubble under the ruler, as close to the
    // playhead as the canvas allows.
    double x = std::clamp(centre, 2.0, std::max(2.0, w - bw - 2));
    return {x, BubbleSide::Below};
}

}  // namespace ui
