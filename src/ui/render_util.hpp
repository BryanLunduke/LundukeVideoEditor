// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Small renders for the UI: a frame of a project as a pixbuf (effects
// gallery, export and recovery thumbnails, title previews), and the title
// presets shared by the Titles gallery and Add Text.

#include "../engine/timeline.hpp"

#include <gtkmm.h>

#include <string>
#include <vector>

namespace ui {

// The project's picture at t, `width` pixels wide. Null if nothing renders.
Glib::RefPtr<Gdk::Pixbuf> frame_pixbuf(const lve::Project &p, lve::Micros t, int width, bool effects = true);

const std::vector<std::string> &title_presets();
// A text clip for preset `name`, placed for the project's size, starting at t.
lve::Clip title_preset(const std::string &name, const lve::Project &p, lve::Micros t);
// A preview of a title preset on a dark backdrop, `width` pixels wide.
Glib::RefPtr<Gdk::Pixbuf> title_preview(const std::string &name, int width);

// Title looks for the Text card: name, and how they change a style.
struct TitleLook {
    const char *name;
    void (*apply)(lve::TextStyle &s);
};
const std::vector<TitleLook> &title_looks();

}  // namespace ui
