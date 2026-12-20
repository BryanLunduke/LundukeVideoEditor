// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Timeline minimap mapping: the overview strip covers the whole sequence,
// and a viewport window on it is the part the timeline canvas is showing.
// Pure numbers, so pan and zoom can be tested without a window.

#include "timeline.hpp"

#include <algorithm>
#include <cmath>

namespace lve {

struct MinimapMap {
    Micros duration = 0;  // sequence length
    double width = 1;     // minimap pixels
    double scroll = 0;    // timeline view start, seconds
    double pps = 40;      // timeline pixels per second
    double canvas_w = 1;  // timeline canvas width, pixels

    double seconds() const { return std::max(1e-6, double(std::max<Micros>(duration, 1)) / kSecond); }

    double x_of(Micros t) const {
        const double u = std::clamp(double(t) / kSecond / seconds(), 0.0, 1.0);
        return u * std::max(1.0, width);
    }

    Micros time_at(double x) const {
        const double u = std::clamp(x / std::max(1.0, width), 0.0, 1.0);
        return Micros(std::llround(u * seconds() * kSecond));
    }

    // Viewport window on the minimap: left edge and width, in minimap pixels.
    void viewport(double &x, double &w) const {
        const double view = std::max(1e-6, canvas_w / std::max(1e-6, pps));
        const double total = seconds();
        x = std::clamp(scroll / total, 0.0, 1.0) * width;
        w = std::clamp(view / total, 0.0, 1.0) * width;
        if (x + w > width)
            x = std::max(0.0, width - w);
        w = std::max(4.0, w);
    }

    // Drag the viewport so its left edge sits at minimap x. Returns the new
    // timeline scroll in seconds.
    double scroll_for_viewport_x(double x) const {
        double vx = 0, vw = 0;
        viewport(vx, vw);
        const double total = seconds();
        const double view = std::max(1e-6, canvas_w / std::max(1e-6, pps));
        const double max_scroll = std::max(0.0, total - view);
        const double u = std::clamp(x / std::max(1.0, width), 0.0, 1.0);
        return std::clamp(u * total, 0.0, max_scroll);
    }

    // Resize the viewport by dragging an edge. `left` / `right` are minimap
    // pixels. Writes the new pps and scroll.
    void zoom_viewport(double left, double right, double &out_pps, double &out_scroll) const {
        if (right < left)
            std::swap(left, right);
        left = std::clamp(left, 0.0, width);
        right = std::clamp(right, 0.0, width);
        const double span_px = std::max(8.0, right - left);
        const double span_s = span_px / std::max(1.0, width) * seconds();
        out_pps = std::clamp(canvas_w / std::max(1e-6, span_s), 1.0, 600.0);
        const double view = canvas_w / out_pps;
        const double max_scroll = std::max(0.0, seconds() - view);
        out_scroll = std::clamp(left / std::max(1.0, width) * seconds(), 0.0, max_scroll);
    }
};

}  // namespace lve
