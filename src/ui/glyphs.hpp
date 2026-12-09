// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// One flat icon set for the whole editor, drawn with cairo on a 16-unit
// grid in the widget's text colour, so it follows the theme and states
// (hover, disabled, checked) and looks the same on every LCOS icon theme.

#include <gtkmm.h>

#include <string>

namespace glyph {

// Draw glyph `name` in an s x s box at the current origin, in the current
// source colour.
void draw(const Cairo::RefPtr<Cairo::Context> &cr, const std::string &name, double s);
bool known(const std::string &name);

// A small widget showing one glyph in the style's foreground colour.
class Icon : public Gtk::DrawingArea {
public:
    explicit Icon(const std::string &name, int size = 16);
    void set(const std::string &name);
    const std::string &name() const { return name_; }
    // Override the colour (e.g. white on an accent button); a < 0 = style colour.
    void set_color(double r, double g, double b, double a = 1) { r_ = r, g_ = g, b_ = b, a_ = a, queue_draw(); }

protected:
    bool on_draw(const Cairo::RefPtr<Cairo::Context> &cr) override;

private:
    std::string name_;
    int size_;
    double r_ = 0, g_ = 0, b_ = 0, a_ = -1;
};

// Flat toolbar buttons: glyph, optional label, tooltip.
Gtk::Button *button(const std::string &glyph, const std::string &tip, const std::string &label = "",
                    const std::string &css_class = "tbtn");
Gtk::ToggleButton *toggle(const std::string &glyph, const std::string &tip, const std::string &label = "",
                          const std::string &css_class = "tbtn");
// Change the glyph shown on a button made by button()/toggle().
void set_button_glyph(Gtk::Button &b, const std::string &glyph);

}  // namespace glyph
