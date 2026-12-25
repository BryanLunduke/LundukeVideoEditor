// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The middle of Layout A: the preview picture with on-picture handles for
// text, images and picture-in-picture, the transport, quality, monitor
// volume, fullscreen and the level meters.

#include "../editor.hpp"
#include "../preview/preview_area.hpp"
#include "../preview/preview_engine.hpp"
#include "../engine/tracker.hpp"
#include "render_util.hpp"
#include "widgets.hpp"

#include <gtkmm.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

struct SwsContext;

class PreviewPanel : public Gtk::Box {
public:
    explicit PreviewPanel(Editor &editor);
    // Esc: drop a move or resize on the picture (the caller puts the project back).
    bool cancel_drag();
    ~PreviewPanel() override;

    lve::PreviewEngine &engine() { return *engine_; }
    PreviewArea &area() { return area_; }

    void toggle_play();
    void play(double speed);
    void pause();
    // Silence the monitor (voice-over recording) and give its level back.
    void mute_monitor(bool on);
    // J/K/L: L faster forward, J faster backward, K pause.
    void shuttle(int dir);
    void step(int frames);
    void seek(lve::Micros t);
    void set_quality(const std::string &id);  // "full", "half", "quarter"
    void set_compact(bool on);
    // Short windows hide the start-screen mark so the heading stays on screen.
    void set_short(bool on);
    // Redraw the picture, start screen, and transport after a pane or window resize.
    void repaint();
    std::string quality() const { return quality_.active(); }
    void set_compare(bool on);
    void set_safe_area(bool on);
    // PW3: zebras / false colour on the picture shown ("off", "zebra",
    // "false"); display only, never exported.
    void set_exposure_overlay(const std::string &mode, double zebra_ire = 95);
    std::string exposure_overlay() const { return overlay_mode_; }
    // FW7 two-up trim view over the picture: the frames at timeline times a
    // and b side by side with labels, until hide_two_up().
    void show_two_up(lve::Micros a, lve::Micros b, const std::string &label_a, const std::string &label_b);
    void hide_two_up();
    // Each new preview picture, before overlays (the scopes).
    std::function<void(const AVFrame *)> on_picture;
    // Playback started (the source monitor pauses).
    std::function<void()> on_play;

    // Start screen (empty project): "import", "open", "sample", "recent:<path>".
    sigc::signal<void(std::string)> signal_start;
    void set_recent(const std::vector<std::string> &paths);
    void set_busy(const std::string &text);  // "" = not busy
    // Arrow keys nudge the selected picture when the preview has focus.
    bool picture_focused() const { return handles_.has_focus(); }
    bool nudge(int dx, int dy);
    // Motion tracking: drag a box on the picture. Project pixels.
    void set_track_mode(bool on);
    bool track_mode() const { return track_mode_; }
    lve::TrackBox track_box() const { return track_box_; }
    sigc::signal<void()> signal_track_box;

    sigc::signal<void()> signal_fullscreen;
    sigc::signal<void()> signal_edit_text;  // double-click a text clip

    // Measurements (bench and status bar).
    double last_seek_ms() const { return last_seek_ms_; }
    double last_edit_ms() const { return last_edit_ms_; }
    std::function<void()> on_seek_shown, on_edit_shown;

private:
    std::string overlay_mode_ = "off";
    struct TwoUp {
        bool on = false;
        lve::Micros a = -1, b = -1;  // wanted
        lve::Micros shown_a = -2, shown_b = -2;
        std::string la, lb;
        Glib::RefPtr<Gdk::Pixbuf> pa, pb;
        sigc::connection idle;
        std::uint64_t gen = 0;
    } two_up_;
    void render_two_up();
    void two_up_ready();
    void stop_two_up_worker();
    double zebra_ire_ = 95;
    int zebra_phase_ = 0;
    struct Box {
        double x = 0, y = 0, w = 0, h = 0;
    };
    void on_frame();
    void on_drawn();
    void update_time();
    void update_play_button();
    bool tick();
    bool picture_rect(double &x, double &y, double &w, double &h) const;
    bool clip_box(const lve::Clip &c, Box &out);
    int hit(double wx, double wy, int *corner);
    bool on_overlay_draw(const Cairo::RefPtr<Cairo::Context> &cr);
    bool on_press(GdkEventButton *e);
    bool on_motion(GdkEventMotion *e);
    bool on_release(GdkEventButton *e);
    bool on_meter_draw(const Cairo::RefPtr<Cairo::Context> &cr);
    void update_start();
    void edit_text_in_place(int clip);

    Editor &editor_;
    std::unique_ptr<lve::PreviewEngine> engine_;
    Glib::Dispatcher frame_ready_;
    Gtk::Overlay overlay_;
    PreviewArea area_;
    Gtk::DrawingArea handles_;
    Gtk::DrawingArea meters_;
    Gtk::Box picture_row_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Box bar_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Label time_;
    Gtk::Label duration_;
    Gtk::Button *start_ = nullptr, *back_ = nullptr, *play_ = nullptr, *fwd_ = nullptr, *end_ = nullptr,
                *full_ = nullptr;
    Segmented quality_;
    // Start screen and busy note, over the picture.
    Gtk::Box start_screen_{Gtk::ORIENTATION_VERTICAL, 10};
    Gtk::DrawingArea *start_mark_ = nullptr;
    Gtk::Label *start_title_ = nullptr;
    Gtk::Label *start_help_ = nullptr;
    Gtk::Box *start_buttons_ = nullptr;
    Gtk::Button *start_open_ = nullptr;
    Gtk::Button *start_sample_ = nullptr;
    bool short_preview_ = false;
    bool compact_preview_ = false;
    void apply_start_density();
    Gtk::Box recent_box_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Box busy_{Gtk::ORIENTATION_HORIZONTAL, 10};
    Gtk::Spinner busy_spin_;
    Gtk::Label busy_label_;
    bool is_busy_ = false;
    // In-place title editing.
    Gtk::Popover text_pop_;
    Gtk::TextView text_edit_;
    int text_clip_ = 0;
    // Before / After divider (0..1 of the picture width).
    double split_ = 0.5;
    bool split_drag_ = false;
    bool guide_x_ = false, guide_y_ = false;
    Gtk::Scale volume_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Widget *vol_icon_ = nullptr;
    double unmuted_volume_ = -1;
    Gtk::Label speed_;
    sigc::connection tick_;
    int tick_ms_ = 33;
    void arm_tick(int ms);

    std::map<std::string, std::pair<int, int>> image_sizes_;
    bool compare_ = false;
    bool safe_area_ = false;

    // On-picture drag.
    int drag_clip_ = 0;
    int drag_corner_ = -1;  // -1 move, 0..3 resize from that corner
    double press_x_ = 0, press_y_ = 0;
    lve::Transform drag_base_;
    Box drag_box_;
    bool dragging_ = false;
    bool track_mode_ = false;
    bool track_drag_ = false;
    lve::TrackBox track_box_{0, 0, 64, 64};
    double track_x0_ = 0, track_y0_ = 0;

    void sync_draft_quality();
    Glib::Dispatcher two_up_dispatch_;
    std::thread two_up_thread_;
    std::mutex two_up_mutex_;
    std::atomic<std::uint64_t> two_up_gen_{0};
    ui::FrameRgba two_up_ra_, two_up_rb_;
    lve::Micros two_up_ready_a_ = -1, two_up_ready_b_ = -1;
    SwsContext *scopes_sws_ = nullptr;
    int scopes_sws_w_ = 0, scopes_sws_h_ = 0, scopes_sws_fmt_ = -1;
    SwsContext *display_sws_ = nullptr;
    int display_sws_w_ = 0, display_sws_h_ = 0, display_sws_fmt_ = -1;
    bool draft_drag_ = false;
    std::uint64_t shown_seek_ = 0;
    std::chrono::steady_clock::time_point seek_time_{}, edit_time_{};
    bool edit_pending_ = false;
    double last_seek_ms_ = 0, last_edit_ms_ = 0;
    float peak_hold_[2] = {0, 0};
    bool meters_dirty_ = true;
};
