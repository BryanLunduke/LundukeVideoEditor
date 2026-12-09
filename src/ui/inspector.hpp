// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The inspector: Clip (placement, volume, link, crossfade), Text (the text
// overlay editor) and Effects (the selected clip's effect stack).

#include "../editor.hpp"

#include <gtkmm.h>

#include <functional>

class Inspector : public Gtk::Notebook {
public:
    explicit Inspector(Editor &editor);
    void show_text_tab() { set_current_page(1); }
    void show_effects_tab() { set_current_page(2); }
    sigc::signal<void(bool)> signal_compare;  // Before / After
    sigc::signal<void(lve::TransitionType)> signal_transition;  // "Starts with" picked
    // Add an effect to the selected clip (menus use it too).
    void add_effect(const std::string &type);

private:
    void sync();
    void sync_effects();
    void build_clip_tab();
    void build_text_tab();
    void build_effects_tab();
    // Change the selected clip. Undo step per call unless a drag is active.
    void change(const std::string &label, const std::function<void(lve::Project &, lve::Clip &)> &fn,
                bool merge = true);
    // A scale whose drag is one undo step.
    void bind_drag(Gtk::Range &r, const std::string &label);
    Gtk::SpinButton *spin(double lo, double hi, double step, int digits);

    Editor &editor_;
    bool syncing_ = false;
    int shown_clip_ = 0;
    std::string effects_sig_;

    // Clip tab.
    Gtk::Box clip_box_{Gtk::ORIENTATION_VERTICAL, 4};
    Gtk::Label clip_title_, clip_info_, clip_times_, clip_empty_;
    Gtk::Entry name_;
    Gtk::Grid xf_grid_;
    Gtk::SpinButton *x_ = nullptr, *y_ = nullptr, *scale_ = nullptr, *rot_ = nullptr, *xfade_ = nullptr;
    Gtk::Scale opacity_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::CheckButton fit_{"Fit to frame"};
    Gtk::Scale volume_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::CheckButton linked_{"Linked"};
    Gtk::Box picture_box_{Gtk::ORIENTATION_VERTICAL, 4}, audio_box_{Gtk::ORIENTATION_VERTICAL, 4};

    // Text tab.
    Gtk::Box text_box_{Gtk::ORIENTATION_VERTICAL, 4};
    Gtk::Label text_empty_;
    Gtk::Box text_controls_{Gtk::ORIENTATION_VERTICAL, 4};
    Gtk::TextView text_;
    Gtk::ComboBoxText font_;
    Gtk::SpinButton *size_ = nullptr, *outline_w_ = nullptr, *pad_ = nullptr, *tx_ = nullptr, *ty_ = nullptr;
    Gtk::ToggleButton bold_, italic_;
    Gtk::ComboBoxText align_, position_, anim_in_, anim_out_;
    Gtk::ColorButton color_, outline_, box_color_, accent_;
    Gtk::CheckButton shadow_{"Drop shadow"}, box_{"Box behind text"}, accent_on_{"Accent bar"};

    // Effects tab.
    Gtk::Box fx_box_{Gtk::ORIENTATION_VERTICAL, 4};
    Gtk::Label fx_title_;
    Gtk::MenuButton fx_add_;
    Gtk::Menu fx_menu_;
    Gtk::ToggleButton compare_{"Before / After"};
    Gtk::Box fx_list_{Gtk::ORIENTATION_VERTICAL, 6};
    Gtk::ScrolledWindow fx_scroll_;
};
