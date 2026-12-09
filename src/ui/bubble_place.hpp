// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Where the playhead's timecode bubble goes in the ruler, so it never covers
// a marker flag: centred on the line, else just beside it or just past the
// flag in its way, else under the ruler. Pure geometry, so it can be tested without a window.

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
    Below,   // under the ruler, centred: no room left in the ruler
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
    // Right of the line. If a flag starts there, jump past that flag (and any
    // flag right after it) so the bubble sits just beyond it.
    double right = px + gap;
    for (int guard = 0; guard < 64; ++guard) {
        double end = right;
        for (const Span &f : flags)
            if (right < f.b + gap && f.a - gap < right + bw)
                end = std::max(end, f.b + gap);
        if (end == right)
            break;
        right = end;
    }
    const bool right_ok = right >= px && right + bw <= w - 2 && !hits(right, right + bw);
    // Left of the line, jumping past flags the same way.
    double left = px - gap - bw;
    for (int guard = 0; guard < 64; ++guard) {
        double start = left;
        for (const Span &f : flags)
            if (left < f.b + gap && f.a - gap < left + bw)
                start = std::min(start, f.a - gap - bw);
        if (start == left)
            break;
        left = start;
    }
    const bool left_ok = left + bw <= px && left >= 2 && !hits(left, left + bw);
    // Prefer the side nearest the line.
    if (right_ok && (!left_ok || right - px <= px - (left + bw)))
        return {right, BubbleSide::Right};
    if (left_ok)
        return {left, BubbleSide::Left};
    // No room in the ruler: drop the bubble under it, as close to the
    // playhead as the canvas allows.
    double x = std::clamp(centre, 2.0, std::max(2.0, w - bw - 2));
    return {x, BubbleSide::Below};
}

}  // namespace ui
