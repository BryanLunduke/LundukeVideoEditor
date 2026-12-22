// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Small renders for the UI: a frame of a project as a pixbuf (effects
// gallery, export and recovery thumbnails, title previews), and the title
// presets shared by the Titles gallery and Add Text.

#include "../engine/timeline.hpp"

#include <gtkmm.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ui {

// The project's picture at t, `width` pixels wide. Null if nothing renders.
Glib::RefPtr<Gdk::Pixbuf> frame_pixbuf(const lve::Project &p, lve::Micros t, int width, bool effects = true);

// Same picture as RGBA bytes, safe to call off the UI thread.
struct FrameRgba {
    int w = 0, h = 0;
    std::vector<std::uint8_t> px;
};
FrameRgba frame_rgba(const lve::Project &p, lve::Micros t, int width, bool effects = true);
Glib::RefPtr<Gdk::Pixbuf> pixbuf_from_rgba(const FrameRgba &f);

const std::vector<std::string> &title_presets();
// A text clip for preset `name`, placed for the project's size, starting at t.
// text_scale enlarges the text (gallery previews only; 1.0 for real titles).
lve::Clip title_preset(const std::string &name, const lve::Project &p, lve::Micros t, double text_scale = 1.0);
// A preview of a title preset on a dark backdrop, `width` pixels wide.
// A preview of a title preset for a gallery tile WIDTH x HEIGHT (HEIGHT 0: 16:9).
// STEP 0..7 shows the animation in (hover scrub); -1 is the settled title.
Glib::RefPtr<Gdk::Pixbuf> title_preview(const std::string &name, int width, int height = 0, int step = -1);

// Title looks for the Text card: name, and how they change a style.
struct TitleLook {
    const char *name;
    void (*apply)(lve::TextStyle &s);
};
const std::vector<TitleLook> &title_looks();

}  // namespace ui
