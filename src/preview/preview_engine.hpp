// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Live preview: a worker thread renders timeline frames through the
// Compositor (the same filter graphs export uses) and hands the newest one to
// the GUI. Playing follows a clock and skips frames it cannot make in time;
// a seek (scrub) always wins over playback.
//
// The spike has no sound output, so the clock is the wall clock. In v0.1 the
// audio device clock drives it (see docs/PROPOSAL.md 3.4).

#include "../engine/compositor.hpp"
#include "../engine/timeline.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace lve {

struct PreviewFrame {
    FramePtr frame;          // RGBA
    Micros time = 0;
    std::uint64_t seek_id = 0;  // non-zero: the answer to that seek
    std::chrono::steady_clock::time_point seek_requested{};
    double render_ms = 0;
};

struct PreviewStats {
    double render_fps = 0;   // frames rendered per second, last second
    long rendered = 0;
    long skipped = 0;        // frames the clock skipped while playing
    double last_render_ms = 0;
    double last_seek_ms = 0;  // seek request to frame ready (worker side)
};

class PreviewEngine {
public:
    PreviewEngine(Project &project, std::mutex &project_mutex);
    ~PreviewEngine();

    // scale 1.0 = Full, 0.5 = Half.
    void set_quality(double scale, bool proxies);
    void play();
    void pause();
    bool playing() const { return playing_; }
    // Render as fast as possible instead of following the clock (bench).
    void set_uncapped(bool on) { uncapped_ = on; }
    // Scrub. The newest request wins; returns its id.
    std::uint64_t seek(Micros t);
    // The project changed: show the current frame again.
    void refresh();
    Micros position() const { return position_; }

    // Called on the worker thread when a frame is ready (use a Dispatcher).
    void set_notify(std::function<void()> fn) { notify_ = std::move(fn); }
    // GUI thread: the newest frame, or empty.
    PreviewFrame take();
    PreviewStats stats();

private:
    void run();
    void publish(PreviewFrame f);

    Project &project_;
    std::mutex &project_mutex_;
    // The worker renders from its own copy, refreshed when the revision
    // changes, so the GUI never waits for a frame to finish.
    Project snapshot_;
    std::unique_ptr<Compositor> comp_;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool quit_ = false;
    bool dirty_ = true;
    bool quality_changed_ = true;
    double scale_ = 0.5;
    bool proxies_ = false;
    std::atomic<bool> playing_{false};
    std::atomic<bool> uncapped_{false};
    bool seek_pending_ = false;
    Micros seek_target_ = 0;
    std::uint64_t seek_id_ = 0;
    std::chrono::steady_clock::time_point seek_time_{};
    std::atomic<Micros> position_{0};

    std::mutex frame_mutex_;
    PreviewFrame latest_;
    bool has_latest_ = false;
    PreviewStats stats_;
    std::function<void()> notify_;
    std::thread thread_;
};

}  // namespace lve
