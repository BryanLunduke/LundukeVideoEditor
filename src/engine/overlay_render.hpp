// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Text and image overlays become BGRA frames (straight alpha) that the filter
// graph lays over the picture. Text is drawn with pango-cairo, the same way
// Lunduke Paint draws text.

#include "av.hpp"
#include "timeline.hpp"

namespace lve {

// `scale` is the preview scale (1.0 for Full and export, 0.5 for Half).
FramePtr render_text(const TextStyle &style, double scale);
FramePtr render_image(const std::string &png_path, double scale);

}  // namespace lve
