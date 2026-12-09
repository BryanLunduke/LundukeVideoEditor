// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The editor's look: a fully dark window for this app only (the rest of
// LCOS keeps its own theme), the LCOS accent colours, and the colours the
// cairo-drawn parts share (timeline, preview, cards, thumbnails).

#include <gtkmm.h>

namespace theme {

struct Rgb {
    double r, g, b;
};

// LCOS green for filled controls and text on dark surfaces; neon only for
// thin accents (selection rings, snap guides, meters), never for text on a
// light fill.
constexpr Rgb kAccent{0.184, 0.702, 0.267};     // #2fb344
constexpr Rgb kAccentHi{0.224, 1.0, 0.078};     // #39ff14
constexpr Rgb kPlayhead{1.0, 0.36, 0.31};       // coral
constexpr Rgb kMarker{0.98, 0.78, 0.25};        // amber flags
constexpr Rgb kTimelineBg{0.085, 0.095, 0.11};
constexpr Rgb kMonitorBg{0.055, 0.062, 0.074};

// Clip colours by kind.
constexpr Rgb kVideo{0.31, 0.49, 0.75};
constexpr Rgb kPicture{0.23, 0.65, 0.63};
constexpr Rgb kTitle{0.88, 0.63, 0.19};
constexpr Rgb kVoice{0.25, 0.65, 0.42};
constexpr Rgb kMusic{0.52, 0.40, 0.77};
// Audio tracks after the first two cycle through these.
Rgb audio_color(int index);

inline Rgb mix(Rgb a, Rgb b, double t) {
    return {a.r * (1 - t) + b.r * t, a.g * (1 - t) + b.g * t, a.b * (1 - t) + b.b * t};
}

// Dark variant + app CSS. Call once after Gtk::Application startup.
void apply();
// GTK's "enable animations" setting; motion is skipped when it is off.
bool animations();

void rounded_rect(const Cairo::RefPtr<Cairo::Context> &cr, double x, double y, double w, double h, double r);
// Text in the widget's font, anchored at (x, y) = left/centre/right, middle.
// Returns the width drawn.
double text(const Cairo::RefPtr<Cairo::Context> &cr, Gtk::Widget &w, double x, double y, const std::string &s,
            double size, bool bold, double r, double g, double b, double a = 1, char anchor = 'l',
            double max_width = -1, bool mono = false);
// A pill with text, e.g. the snap label or a timecode bubble.
void pill(const Cairo::RefPtr<Cairo::Context> &cr, Gtk::Widget &w, double x, double y, const std::string &s,
          Rgb fg, double size = 8.5, bool bold = true);
// The LV mark (rounded square with a play triangle), for empty states and About.
void draw_mark(const Cairo::RefPtr<Cairo::Context> &cr, double x, double y, double size);

}  // namespace theme
