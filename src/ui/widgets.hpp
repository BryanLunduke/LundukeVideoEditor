// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Small shared widgets for the polished UI: a segmented control, cards with
// a header (optionally collapsible, with an on/off eye), a slider with an
// inline number, and the app's settings file (layout memory, tour seen).

#include "glyphs.hpp"

#include <gtkmm.h>

#include <functional>
#include <string>
#include <vector>

// Full / Half / Quarter style buttons: one is on.
class Segmented : public Gtk::Box {
public:
    Segmented();
    Gtk::ToggleButton *add_item(const std::string &id, const std::string &label, const std::string &tip = "",
                           const std::string &glyph = "");
    void set_active(const std::string &id);  // no signal
    std::string active() const { return active_; }
    sigc::signal<void(std::string)> signal_changed;

private:
    std::vector<std::pair<std::string, Gtk::ToggleButton *>> items_;
    std::string active_;
    bool syncing_ = false;
};

// A card: header row (title, optional eye toggle, extra widgets) + body.
class Card : public Gtk::Box {
public:
    explicit Card(const std::string &title, bool collapsible = false);
    Gtk::Box &body() { return body_; }
    Gtk::Box &header_end() { return head_end_; }
    void set_title(const std::string &t);
    // An eye toggle in the header (effects on/off).
    Gtk::ToggleButton *add_eye(const std::string &tip);
    void set_expanded(bool on);
    bool expanded() const { return expanded_; }

private:
    Gtk::Box head_{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Box head_end_{Gtk::ORIENTATION_HORIZONTAL, 2};
    Gtk::Label title_;
    Gtk::Revealer reveal_;
    Gtk::Box body_{Gtk::ORIENTATION_VERTICAL, 6};
    glyph::Icon *chev_ = nullptr;
    bool expanded_ = true;
};

// Label and number on one row, slider underneath, both on one adjustment.
// A slider beside the number is wider than the inspector at the default size.
class NumberSlider : public Gtk::Box {
public:
    NumberSlider(const std::string &label, double lo, double hi, double step, int digits, const std::string &unit = "");
    Gtk::Scale &scale() { return scale_; }
    Gtk::SpinButton &spin() { return spin_; }
    Glib::RefPtr<Gtk::Adjustment> adjustment() { return adj_; }
    double value() const { return adj_->get_value(); }
    void set_value(double v);
    void add_mark(double v) { scale_.add_mark(v, Gtk::POS_BOTTOM, ""); }

private:
    Glib::RefPtr<Gtk::Adjustment> adj_;
    Gtk::Label label_;
    Gtk::Scale scale_;
    Gtk::SpinButton spin_;
    Gtk::Label unit_;
};

Gtk::Label *cap_label(const std::string &text);  // small bold dim heading
Gtk::Label *dim_text(const std::string &text, bool wrap = false);

// ~/.config/lunduke-video-editor/settings.ini
namespace app_settings {
int get_int(const std::string &key, int fallback);
void set_int(const std::string &key, int value);
bool get_bool(const std::string &key, bool fallback);
void set_bool(const std::string &key, bool value);
std::string get_string(const std::string &key, const std::string &fallback);
void set_string(const std::string &key, const std::string &value);
}  // namespace app_settings

// Simple hides film/pro controls; Advanced shows everything. Persisted in
// settings.ini. Switching never touches the project.
bool simple_interface();
void set_simple_interface(bool on);
