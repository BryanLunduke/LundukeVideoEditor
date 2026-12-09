// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Video scopes (PW3) and exposure overlays, computed from the preview's
// RGBA picture (full-range BT.709 R'G'B', what a player shows): luma
// waveform, RGB parade, vectorscope, histogram, zebras and false colour.

#include "av.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace lve {

// A premultiplied ARGB32 picture (Cairo's format), drawn by the UI.
struct ScopeImage {
    int width = 0, height = 0;
    std::vector<std::uint32_t> pixels;
};

enum class ScopeKind { Waveform, Parade, Vectorscope, Histogram };

// Render a scope of an RGBA frame into `out` (w x h). Large frames are
// sampled (every pixel up to ~1 Mpx, then a grid), so it stays cheap.
void render_scope(const AVFrame *rgba, ScopeKind kind, int w, int h, ScopeImage &out);

// Histograms: [0] R, [1] G, [2] B, [3] luma (BT.709 Y').
using Histogram = std::array<std::array<std::uint32_t, 256>, 4>;
void histogram(const AVFrame *rgba, Histogram &out);

// BT.709 Y' (0..255) of a full-range R'G'B' pixel; and Cb, Cr (-128..127).
int luma709(int r, int g, int b);
void chroma709(int r, int g, int b, double &cb, double &cr);

// Exposure overlays, in place on an RGBA frame (display only).
// Zebras: diagonal stripes where luma >= level (0..100 IRE, full range).
void apply_zebra(AVFrame *rgba, double level_ire, int phase = 0);
// False colour (IRE bands): purple <2.5, blue <10, teal 10..20, grey,
// green 38..42 (18% grey), grey, pink 52..56 (skin), grey, yellow 93..99,
// red >= 99.
void apply_false_colour(AVFrame *rgba);
// The false colour band for a luma (0..255), as RGB; returns false for
// "keep the picture's grey".
bool false_colour_of(int y, int &r, int &g, int &b);

}  // namespace lve
