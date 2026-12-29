// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Small GTK helpers shared by the panels.

#include <gtkmm.h>

#include <string>

// An icon from the theme if it has one, else a short text label.
inline void set_button_icon(Gtk::Button &b, const std::string &icon, const std::string &fallback,
                            const std::string &label = "") {
    auto theme = Gtk::IconTheme::get_default();
    if (!icon.empty() && theme && theme->has_icon(icon)) {
        auto *img = Gtk::manage(new Gtk::Image());
        img->set_from_icon_name(icon, Gtk::ICON_SIZE_SMALL_TOOLBAR);
        if (label.empty()) {
            b.set_image(*img);
        } else {
            b.set_image(*img);
            b.set_label(label);
            b.set_always_show_image(true);
        }
    } else {
        b.set_label(label.empty() ? fallback : fallback + " " + label);
    }
}

inline Gtk::Button *icon_button(const std::string &icon, const std::string &fallback, const std::string &tip,
                                const std::string &label = "") {
    auto *b = Gtk::manage(new Gtk::Button());
    set_button_icon(*b, icon, fallback, label);
    b->set_tooltip_text(tip);
    b->set_focus_on_click(false);
    return b;
}

inline Gtk::ToggleButton *icon_toggle(const std::string &icon, const std::string &fallback, const std::string &tip,
                                      const std::string &label = "") {
    auto *b = Gtk::manage(new Gtk::ToggleButton());
    set_button_icon(*b, icon, fallback, label);
    b->set_tooltip_text(tip);
    b->set_focus_on_click(false);
    return b;
}

// Keep a combo wide enough for its default value, but stop a long item
// (a font family, "Interlaced, bottom first") from setting the panel width.
inline void fit_combo(Gtk::ComboBox &cb, int width_chars = 14) {
    cb.set_hexpand(true);
    for (Gtk::CellRenderer *cell : cb.get_cells()) {
        if (auto *text = dynamic_cast<Gtk::CellRendererText *>(cell)) {
            text->property_ellipsize() = Pango::ELLIPSIZE_END;
            text->property_width_chars() = width_chars;
        }
    }
}

// Bold section heading for the inspector.
inline Gtk::Label *heading(const std::string &text) {
    auto *l = Gtk::manage(new Gtk::Label());
    l->set_markup("<b>" + Glib::Markup::escape_text(text) + "</b>");
    l->set_xalign(0);
    l->set_margin_top(6);
    return l;
}

inline Gtk::Label *dim_label(const std::string &text) {
    auto *l = Gtk::manage(new Gtk::Label(text));
    l->set_xalign(1);
    l->get_style_context()->add_class("dim-label");
    return l;
}

// Run a modal message dialog.
inline void message(Gtk::Window &parent, const std::string &title, const std::string &detail,
                    Gtk::MessageType type = Gtk::MESSAGE_ERROR) {
    Gtk::MessageDialog d(parent, title, false, type, Gtk::BUTTONS_OK, true);
    if (!detail.empty())
        d.set_secondary_text(detail);
    d.run();
}
