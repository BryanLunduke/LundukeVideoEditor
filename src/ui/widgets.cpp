// SPDX-License-Identifier: GPL-3.0-or-later
#include "widgets.hpp"

#include <glib/gstdio.h>

Segmented::Segmented() : Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 2) {
    get_style_context()->add_class("seg");
    set_valign(Gtk::ALIGN_CENTER);
}

Gtk::ToggleButton *Segmented::add_item(const std::string &id, const std::string &label, const std::string &tip,
                                  const std::string &g) {
    Gtk::ToggleButton *b = nullptr;
    if (!g.empty()) {
        b = glyph::toggle(g, tip, label, "");
    } else {
        b = Gtk::manage(new Gtk::ToggleButton(label));
        b->set_focus_on_click(false);
        if (!tip.empty())
            b->set_tooltip_text(tip);
    }
    items_.push_back({id, b});
    pack_start(*b, Gtk::PACK_SHRINK);
    b->signal_toggled().connect([this, id, b] {
        if (syncing_)
            return;
        if (!b->get_active()) {
            // Clicking the active one keeps it on.
            if (active_ == id) {
                syncing_ = true;
                b->set_active(true);
                syncing_ = false;
            }
            return;
        }
        set_active(id);
        signal_changed.emit(id);
    });
    if (items_.size() == 1)
        set_active(id);
    return b;
}

void Segmented::set_active(const std::string &id) {
    syncing_ = true;
    active_ = id;
    for (auto &[i, b] : items_)
        b->set_active(i == id);
    syncing_ = false;
}

Card::Card(const std::string &title, bool collapsible) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6) {
    get_style_context()->add_class("card");
    set_border_width(0);
    property_margin() = 0;
    auto *pad = this;
    pad->set_spacing(6);
    head_.get_style_context()->add_class("card-head");
    head_.set_margin_start(10);
    head_.set_margin_end(6);
    head_.set_margin_top(6);
    title_.set_xalign(0);
    title_.set_ellipsize(Pango::ELLIPSIZE_END);
    title_.set_hexpand(true);
    title_.get_style_context()->add_class("cap");
    set_title(title);
    if (collapsible) {
        auto *ev = Gtk::manage(new Gtk::EventBox());
        auto *hb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
        chev_ = Gtk::manage(new glyph::Icon("chev", 12));
        hb->pack_start(*chev_, Gtk::PACK_SHRINK);
        hb->pack_start(title_, Gtk::PACK_EXPAND_WIDGET);
        ev->add(*hb);
        ev->signal_button_press_event().connect([this](GdkEventButton *e) {
            if (e->button == 1 && e->type == GDK_BUTTON_PRESS)
                set_expanded(!expanded_);
            return true;
        });
        head_.pack_start(*ev, Gtk::PACK_EXPAND_WIDGET);
    } else {
        head_.pack_start(title_, Gtk::PACK_EXPAND_WIDGET);
    }
    head_.pack_end(head_end_, Gtk::PACK_SHRINK);
    pack_start(head_, Gtk::PACK_SHRINK);
    body_.set_margin_start(10);
    body_.set_margin_end(10);
    body_.set_margin_bottom(10);
    reveal_.set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    reveal_.set_transition_duration(150);
    reveal_.add(body_);
    reveal_.set_reveal_child(true);
    pack_start(reveal_, Gtk::PACK_SHRINK);
}

void Card::set_title(const std::string &t) { title_.set_text(t); }

Gtk::ToggleButton *Card::add_eye(const std::string &tip) {
    auto *b = glyph::toggle("eye", tip, "", "tbtn");
    b->signal_toggled().connect([b] { glyph::set_button_glyph(*b, b->get_active() ? "eye" : "eyeoff"); });
    head_end_.pack_start(*b, Gtk::PACK_SHRINK);
    return b;
}

void Card::set_expanded(bool on) {
    expanded_ = on;
    reveal_.set_reveal_child(on);
    if (chev_)
        chev_->set(on ? "chev" : "chevr");
}

NumberSlider::NumberSlider(const std::string &label, double lo, double hi, double step, int digits,
                           const std::string &unit)
    : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 2), adj_(Gtk::Adjustment::create(lo, lo, hi, step, step * 10, 0)),
      label_(label), scale_(adj_, Gtk::ORIENTATION_HORIZONTAL), spin_(adj_, step, digits), unit_(unit) {
    // Label and number on the first row, slider underneath. A slider beside
    // the spin buttons is still wider than the inspector at the default size.
    label_.set_xalign(0);
    label_.set_ellipsize(Pango::ELLIPSIZE_END);
    label_.set_hexpand(true);
    label_.get_style_context()->add_class("dim");
    scale_.set_draw_value(false);
    scale_.set_digits(digits);
    scale_.get_style_context()->add_class("slim");
    scale_.set_hexpand(true);
    spin_.set_numeric(true);
    spin_.set_width_chars(4);
    spin_.set_digits(digits);
    spin_.get_style_context()->add_class("num");
    // The mouse wheel scrolls the panel, not the value, unless the slider
    // or number box has the keyboard focus (long panels such as Colour are
    // scrolled over many sliders).
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&scale_, &spin_})
        w->signal_scroll_event().connect(
            [w](GdkEventScroll *e) {
                if (w->has_focus())
                    return false;
                if (GtkWidget *sc = gtk_widget_get_ancestor(GTK_WIDGET(w->gobj()), GTK_TYPE_SCROLLED_WINDOW))
                    gtk_widget_event(sc, reinterpret_cast<GdkEvent *>(e));
                return true;
            },
            false);
    auto *top = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    top->pack_start(label_, Gtk::PACK_EXPAND_WIDGET);
    top->pack_start(spin_, Gtk::PACK_SHRINK);
    if (!unit.empty()) {
        unit_.get_style_context()->add_class("dim");
        unit_.set_width_chars(2);
        unit_.set_xalign(0);
        top->pack_start(unit_, Gtk::PACK_SHRINK);
    }
    pack_start(*top, Gtk::PACK_SHRINK);
    pack_start(scale_, Gtk::PACK_SHRINK);
}

void NumberSlider::set_value(double v) { adj_->set_value(v); }

Gtk::Label *cap_label(const std::string &text) {
    auto *l = Gtk::manage(new Gtk::Label(text));
    l->set_xalign(0);
    l->get_style_context()->add_class("cap");
    return l;
}

Gtk::Label *dim_text(const std::string &text, bool wrap) {
    auto *l = Gtk::manage(new Gtk::Label(text));
    l->set_xalign(0);
    l->get_style_context()->add_class("dim");
    if (wrap) {
        l->set_line_wrap(true);
        l->set_max_width_chars(30);
    }
    return l;
}

namespace app_settings {
namespace {
std::string path() {
    return Glib::build_filename(Glib::get_user_config_dir(), "lunduke-video-editor", "settings.ini");
}
Glib::KeyFile &file() {
    static Glib::KeyFile kf;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        try {
            kf.load_from_file(path());
        } catch (...) {
        }
    }
    return kf;
}
void save() {
    try {
        g_mkdir_with_parents(Glib::path_get_dirname(path()).c_str(), 0755);
        file().save_to_file(path());
    } catch (...) {
    }
}
}  // namespace

int get_int(const std::string &key, int fallback) {
    try {
        if (file().has_key("ui", key))
            return file().get_integer("ui", key);
    } catch (...) {
    }
    return fallback;
}
void set_int(const std::string &key, int value) {
    file().set_integer("ui", key, value);
    save();
}
bool get_bool(const std::string &key, bool fallback) {
    try {
        if (file().has_key("ui", key))
            return file().get_boolean("ui", key);
    } catch (...) {
    }
    return fallback;
}
void set_bool(const std::string &key, bool value) {
    file().set_boolean("ui", key, value);
    save();
}
std::string get_string(const std::string &key, const std::string &fallback) {
    try {
        if (file().has_key("ui", key))
            return file().get_string("ui", key);
    } catch (...) {
    }
    return fallback;
}
void set_string(const std::string &key, const std::string &value) {
    file().set_string("ui", key, value);
    save();
}
}  // namespace app_settings

bool simple_interface() { return app_settings::get_string("interface_mode", "advanced") == "simple"; }
void set_simple_interface(bool on) { app_settings::set_string("interface_mode", on ? "simple" : "advanced"); }
