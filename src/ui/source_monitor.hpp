// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// FW6: the source monitor. A second, small viewer beside the timeline's:
// open a file from the bin (or match-frame a clip), scrub it, mark In and
// Out, and Insert (,) or Overwrite (.) that part at the playhead on the
// targeted tracks. Fix 1: it plays with sound (SourceSound), and the
// picture follows the sound; J/K/L shuttle as in the timeline's viewer.

#include "../engine/compositor.hpp"
#include "../engine/timeline.hpp"
#include "../preview/source_sound.hpp"

#include <gtkmm.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <string>

class SourceMonitor : public Gtk::Box {
public:
    SourceMonitor();
    ~SourceMonitor() override;

    // Show `m` at source time `pos`, with In and Out (-1 = not set).
    void open(const lve::MediaItem &m, double project_fps, lve::Micros in = -1, lve::Micros out = -1, lve::Micros pos = 0);
    void close();
    bool loaded() const { return !media_.path.empty(); }
    const lve::MediaItem &media() const { return media_; }
    lve::Micros length() const;
    lve::Micros position() const { return pos_; }
    // Marked range; In defaults to the start, Out to the end.
    lve::Micros in() const { return in_ >= 0 ? in_ : 0; }
    lve::Micros out() const { return out_ >= 0 ? out_ : length(); }
    bool out_marked() const { return out_ >= 0; }
    void mark_in();
    void mark_out();
    void clear_marks();
    void step(int frames);
    void seek(lve::Micros t);
    void toggle_play();
    // speed 1, 2, 4 or -1, -2, -4; 0 pauses.
    void play(double speed);
    void pause();
    // J/K/L: L faster forward, J faster backward, K pause.
    void shuttle(int dir);
    bool playing() const { return play_.connected(); }
    double play_speed() const { return playing() ? speed_ : 0; }
    bool sound_device() const { return sound_.device(); }
    void set_volume(float v) { sound_.set_volume(v); }
    // Playback started (the timeline's viewer pauses).
    sigc::signal<void()> signal_play;
    // Track choices from the project (keeps the current pick when it is
    // still there). 0 = none.
    void set_tracks(const lve::Project &p);
    int picture_target() const;
    int sound_target() const;
    // Keys while it has focus: I, O, Space, J/K/L, arrows, comma, period, Escape.
    bool handle_key(GdkEventKey *e);

    sigc::signal<void(bool)> signal_edit;  // overwrite?
    sigc::signal<void()> signal_closed;

private:
    void render();
    void update_labels();
    bool on_frame_draw(const Cairo::RefPtr<Cairo::Context> &cr);
    bool on_bar_draw(const Cairo::RefPtr<Cairo::Context> &cr);
    void bar_seek(double x);
    lve::Micros frame_len() const;

    lve::MediaItem media_;
    double fps_ = 30;
    lve::Micros pos_ = 0, in_ = -1, out_ = -1;
    lve::Project proj_;
    std::unique_ptr<lve::Compositor> comp_;
    // Perf round 1 (item 11): frames are rendered on a worker thread (the
    // newest request wins) and handed back through a Dispatcher, so a seek,
    // a mark or playback never waits on decoding in the GUI thread.
    // comp_ and proj_ are guarded by render_mutex_.
    void render_worker();
    void frame_ready();
    std::thread render_thread_;
    std::mutex render_mutex_;   // comp_, proj_ (the worker renders under it)
    std::mutex request_mutex_;  // the fields below
    std::condition_variable render_cv_;
    bool render_quit_ = false;
    bool render_wanted_ = false;
    lve::Micros render_at_ = 0;
    std::uint64_t render_gen_ = 0;  // bumped by open() and close()
    std::uint64_t done_gen_ = 0;
    int done_w_ = 0, done_h_ = 0;
    bool done_ = false;
    std::vector<std::uint8_t> done_rgba_;
    Glib::Dispatcher render_dispatch_;
    Glib::RefPtr<Gdk::Pixbuf> frame_;
    sigc::connection play_;
    double speed_ = 1;
    lve::SourceSound sound_;
    Gtk::Label speed_label_;

    Gtk::Box header_{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Label title_;
    Gtk::DrawingArea view_;
    Gtk::DrawingArea bar_;
    Gtk::Box controls_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Label time_, range_;
    Gtk::Button *play_btn_ = nullptr;
    Gtk::Box targets_{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::ComboBoxText vtarget_, atarget_;
    bool bar_drag_ = false;
    std::string tracks_key_;
};
