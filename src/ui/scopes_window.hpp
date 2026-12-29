// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// View > Scopes (PW3, PW4): waveform, RGB parade, vectorscope and
// histogram of the preview picture, exposure overlays (zebras, false
// colour) and an EBU R128 loudness meter. A separate dark window, so it can
// sit on a second screen; it follows the preview frame by frame.

#include "../engine/loudness.hpp"
#include "../engine/scopes.hpp"
#include "widgets.hpp"

#include <gtkmm.h>

#include <functional>

class ScopesWindow : public Gtk::Window {
public:
    explicit ScopesWindow(Gtk::Window &parent);
    ~ScopesWindow() override;
    // A new preview picture (RGBA). Cheap when hidden; throttled to ~20/s.
    void show_picture(const AVFrame *rgba);
    // Loudness to show, polled while visible.
    std::function<lve::Loudness()> loudness_source;
    std::function<void()> on_reset_loudness;
    // Exposure overlay chosen here: "off", "zebra", "false".
    sigc::signal<void(std::string, double)> signal_overlay;
    void set_kind(const std::string &id);

protected:
    bool on_key_press_event(GdkEventKey *e) override;

private:
    bool draw_scope(const Cairo::RefPtr<Cairo::Context> &cr);
    bool draw_loudness(const Cairo::RefPtr<Cairo::Context> &cr);
    bool tick();
    void rerender();

    Segmented kind_;
    Gtk::DrawingArea scope_, meter_;
    Gtk::ComboBoxText overlay_, zebra_level_, target_;
    Gtk::Label numbers_;
    lve::FramePtr last_;
    lve::ScopeImage image_;
    gint64 last_render_ = 0;
    bool dirty_ = false;
    lve::Loudness loud_;
    sigc::connection tick_;
};
