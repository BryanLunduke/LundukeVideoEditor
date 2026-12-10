// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The inspector's Colour tab: how the footage is read (FW2 interpret
// footage), LUTs (PW1: the clip's, its track's) and the primary grade
// (PW2: three colour wheels with a master each, white balance, contrast,
// saturation and curves), with copy, paste and reset. Works on media,
// picture and adjustment-layer clips.

#include "../editor.hpp"
#include "widgets.hpp"

#include <gtkmm.h>

#include <atomic>
#include <functional>
#include <map>
#include <thread>

// A colour wheel: drag anywhere to move the dot (relative, half speed;
// Shift for fine); double-click puts it back in the middle. x, y in -1..1 (inside the unit circle).
class ColourWheel : public Gtk::DrawingArea {
public:
    ColourWheel();
    void set_point(double x, double y);
    double x() const { return x_; }
    double y() const { return y_; }
    sigc::signal<void()> signal_begin, signal_moved, signal_end;

protected:
    bool on_draw(const Cairo::RefPtr<Cairo::Context> &cr) override;
    bool on_button_press_event(GdkEventButton *e) override;
    bool on_button_release_event(GdkEventButton *e) override;
    bool on_motion_notify_event(GdkEventMotion *e) override;

private:
    void move_to(double px, double py, bool fine);
    double x_ = 0, y_ = 0;
    double press_x_ = 0, press_y_ = 0, start_x_ = 0, start_y_ = 0;
    bool dragging_ = false;
};

// A curve editor: click to add a point, drag to move it, double-click a
// point (or drag it off the side) to remove it.
class CurveEditor : public Gtk::DrawingArea {
public:
    CurveEditor();
    void set_points(const std::vector<std::pair<double, double>> &pts, int channel);
    const std::vector<std::pair<double, double>> &points() const { return pts_; }
    sigc::signal<void()> signal_begin, signal_moved, signal_end;

protected:
    bool on_draw(const Cairo::RefPtr<Cairo::Context> &cr) override;
    bool on_button_press_event(GdkEventButton *e) override;
    bool on_button_release_event(GdkEventButton *e) override;
    bool on_motion_notify_event(GdkEventMotion *e) override;

private:
    void to_unit(double px, double py, double &x, double &y) const;
    std::vector<std::pair<double, double>> pts_;
    int channel_ = 0;
    int drag_ = -1;
};

class ColourPanel : public Gtk::Box {
public:
    explicit ColourPanel(Editor &editor);
    ~ColourPanel() override;
    void sync();
    // Copy / paste / reset the selected clip's grade (menus use them too).
    void copy_grade();
    static bool has_copied_grade();  // something for Paste Grade
    void paste_grade();
    void reset_grade();

private:
    void grade_change(const std::string &label, const std::function<void(lve::Grade &)> &fn);
    void begin(const std::string &label);
    void end();
    void interp_change(const std::string &label, const std::function<bool(lve::Project &, lve::Clip &)> &fn);

    Editor &editor_;
    bool syncing_ = false;

    Gtk::Label empty_;
    Gtk::Box body_{Gtk::ORIENTATION_VERTICAL, 10};
    Gtk::Label title_;

    Card interp_card_{"Interpret footage"};
    Gtk::ComboBoxText space_, range_, field_;
    Gtk::SpinButton *rate_ = nullptr;
    Gtk::CheckButton rate_on_{"Play at"};
    Gtk::Label interp_note_;
    // FW11: scan detection and frame-rate conform.
    Gtk::Button detect_{"Detect"};
    Gtk::ComboBoxText motion_;
    Gtk::Box flow_row_{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Button flow_btn_{"Render optical flow"};
    Gtk::ProgressBar flow_bar_;
    Gtk::Label flow_note_;
    void start_job(bool detect);
    bool poll_job();
    std::thread job_;
    sigc::connection job_poll_;  // the 200 ms poll of a running job
    std::atomic<bool> job_stop_{false}, job_done_{false};
    std::atomic<double> job_progress_{0};
    bool job_detect_ = false;
    int job_clip_ = 0;
    std::string job_path_, job_error_;
    int job_field_ = 0;
    std::map<std::string, int> detected_;  // path -> ScanInfo field
    std::map<std::string, int> orders_;    // path -> stored field order

    Card lut_card_{"LUT"};
    Gtk::Label lut_name_;
    Gtk::Button lut_clear_{"\u00d7"};
    NumberSlider lut_mix_{"Mix", 0, 100, 1, 0, "%"};
    Gtk::Label track_lut_name_;
    Gtk::Button track_lut_clear_{"\u00d7"};

    Card grade_card_{"Grade"};
    Gtk::ToggleButton *grade_eye_ = nullptr;
    ColourWheel wheels_[3];
    NumberSlider *masters_[3] = {nullptr, nullptr, nullptr};
    NumberSlider temp_{"Temperature", -100, 100, 1, 0};
    NumberSlider tint_{"Tint", -100, 100, 1, 0};
    NumberSlider contrast_{"Contrast", 0, 200, 1, 0, "%"};
    NumberSlider pivot_{"Pivot", 0, 100, 1, 0, "%"};
    NumberSlider sat_{"Saturation", 0, 200, 1, 0, "%"};
    Segmented curve_ch_;
    int channel_ = 0;
    CurveEditor curve_;
    Gtk::Label grade_note_;
};
