// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Text overlays become BGRA frames (straight alpha) that the filter graph
// lays over the picture. Text is drawn with pango-cairo, the same way
// Lunduke Paint draws text. Images are decoded by FFmpeg (see media.hpp).

#include "av.hpp"
#include "timeline.hpp"

namespace lve {

// `scale` is the output scale (1.0 for Full and 1080p export, 0.5 for Half).
FramePtr render_text(const TextStyle &style, double scale);
// The size render_text would make, without drawing.
void text_size(const TextStyle &style, double scale, int &w, int &h);
// Titles with wrap 0 use a frame-safe width so long lines stay inside.
TextStyle framed_text(const TextStyle &style, int frame_width);
// How a caption clip draws: the track's caption style with the clip's
// words, centred near the bottom (or top) of the frame.
Clip caption_view(const Project &project, const Track &track, const Clip &clip);

}  // namespace lve
