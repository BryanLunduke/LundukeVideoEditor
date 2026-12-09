// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/timeline.hpp"
#include "preview/preview_area.hpp"
#include "preview/preview_engine.hpp"
#include "preview/timeline_view.hpp"

#include <gtkmm.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Engine spike options (lunduke-video-editor --spike DIR ...). Not a user
// feature: they load the generated sample project into Layout A.
struct SpikeOptions {
    std::string dir;          // empty: plain skeleton window
    std::string quality = "half";
    bool proxies = false;
    double start = 0;
    bool play = false;
    std::string bench_out;    // non-empty: run the scripted GUI bench, then quit
};

// Layout A (Classic), as approved in docs/PROPOSAL.md: media bin on the left,
// preview in the middle, inspector on the right, full-width timeline below.
class MainWindow : public Gtk::ApplicationWindow {
public:
    explicit MainWindow(SpikeOptions spike = {});
    ~MainWindow() override;

private:
    void build_menu();
    void show_about();
    void build_skeleton();
    void build_spike();
    void on_frame_ready();
    void on_drawn();
    bool update_stats();
    void set_quality_from_ui();
    void toggle_play();
    void seek(lve::Micros t);
    void bench_step();
    void bench_log(const char *fmt, ...);

    SpikeOptions spike_;
    Gtk::Box root_{Gtk::ORIENTATION_VERTICAL};
    Gtk::MenuBar menubar_;
    Gtk::Paned vertical_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Paned top_left_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Paned top_right_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Frame media_frame_;
    Gtk::Frame preview_frame_;
    Gtk::Frame inspector_frame_;
    Gtk::Frame timeline_frame_;
    Gtk::Label media_label_;
    Gtk::Label preview_label_;
    Gtk::Label inspector_label_;
    Gtk::Label timeline_label_;
    Gtk::Statusbar status_;

    // Spike.
    lve::Project project_;
    std::mutex project_mutex_;
    std::unique_ptr<lve::PreviewEngine> engine_;
    std::unique_ptr<PreviewArea> area_;
    std::unique_ptr<TimelineView> timeline_;
    Glib::Dispatcher frame_ready_;
    Gtk::Box preview_box_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Box transport_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Button play_button_;
    Gtk::Button start_button_;
    Gtk::Label time_label_;
    Gtk::ComboBoxText quality_combo_;
    Gtk::CheckButton proxy_check_{"Proxies"};
    Gtk::Box inspector_box_{Gtk::ORIENTATION_VERTICAL, 6};
    Gtk::Scale pip_opacity_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Scale music_volume_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Entry title_entry_;
    Gtk::Label stats_label_;
    Gtk::ListBox media_list_;
    Gtk::ScrolledWindow media_scroll_;
    int pip_clip_ = 0;
    int title_clip_ = 0;
    int music_track_ = 0;

    // The frame on screen and the seek it answered.
    std::uint64_t shown_seek_id_ = 0;
    std::chrono::steady_clock::time_point shown_seek_time_{};
    double last_screen_seek_ms_ = 0;
    std::chrono::steady_clock::time_point edit_time_{};
    bool edit_pending_ = false;
    double last_edit_ms_ = 0;

    // Scripted bench.
    int bench_phase_ = -1;
    int bench_tick_ = 0;
    long bench_displayed0_ = 0;
    long bench_rendered0_ = 0;
    long bench_skipped0_ = 0;
    std::chrono::steady_clock::time_point bench_t0_{};
    std::vector<double> bench_samples_;
    FILE *bench_file_ = nullptr;
};
