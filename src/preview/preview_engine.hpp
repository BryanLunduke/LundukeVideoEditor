// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Live preview: a worker thread renders timeline frames through the
// Compositor (the same filter graphs export uses) and hands the newest one to
// the GUI. While playing at normal speed an audio thread mixes the sound
// through the AudioMixer and writes it to the sound card; the samples heard
// so far are the clock the picture follows, so picture and sound stay in
// step. Frames that cannot be made in time are skipped. A seek (scrub)
// always wins over playback.

#include "../engine/audio_mixer.hpp"
#include "../engine/compositor.hpp"
#include "../engine/grade.hpp"
#include "../engine/loudness.hpp"
#include "../engine/shuttle_audio.hpp"
#include "audio_output.hpp"
#include "../engine/timeline.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace lve {

struct PreviewFrame {
    FramePtr frame;  // RGBA
    FramePtr before;  // Before/After: the picture without clip effects
    std::shared_ptr<const Lut3D> lut;  // live 3D look, applied in the preview shader
    std::shared_ptr<const Lut3D> lut_b;  // second layer look on a mixed-grade transition
    std::shared_ptr<const Lut3D> lut_post;  // adjustment + output LUT after the mixed composite
    FramePtr layer_a, layer_b;           // ungraded placed layers for the GPU mix
    FramePtr alpha_a, alpha_b;           // placed alpha planes for wipe / fade
    double mix = 0;                      // 0 = layer A, 1 = layer B
    bool mixed_grade = false;
    double compare_split = 0.5;
    bool compare = false;
    Micros time = 0;
    std::uint64_t seek_id = 0;  // non-zero: the answer to that seek
    std::chrono::steady_clock::time_point seek_requested{};
    double render_ms = 0;
};

struct PreviewStats {
    double render_fps = 0;  // frames rendered per second, last second
    long rendered = 0;
    long skipped = 0;  // frames the clock skipped while playing
    double last_render_ms = 0;
    double last_seek_ms = 0;  // seek request to frame ready (worker side)
};

class PreviewEngine {
public:
    PreviewEngine(Project &project, std::mutex &project_mutex);
    ~PreviewEngine();

    // 1.0 Full, 0.5 Half, 0.25 Quarter. Below Full, proxies are used where
    // the lookup has one.
    void set_quality(double scale);
    void set_proxy_lookup(std::function<std::string(const std::string &)> fn);
    // Fix 6: proxies of conformed clips (used when proxies are on).
    void set_conform_proxy_lookup(std::function<std::string(const std::string &, const ConformPlan &)> fn);
    // PF1: use proxies at every quality (Full included), or never.
    void set_use_proxies(bool on);
    bool use_proxies() const { return use_proxies_; }
    // New proxies are ready: reopen the decoders.
    void media_changed();
    long rebuilds() const { return rebuilds_.load(); }
    // speed 1 plays with exact-sync sound; J/L shuttle speeds use ShuttleAudio.
    void play(double speed = 1.0);
    bool shuttle_audio() const { return shuttle_audio_; }
    void pause();
    bool playing() const { return playing_; }
    double speed() const { return speed_; }
    // Render as fast as possible instead of following the clock (bench).
    void set_uncapped(bool on) { uncapped_ = on; }
    // Scrub. The newest request wins; returns its id.
    std::uint64_t seek(Micros t);
    // True for a short window after the last seek, so background work can wait.
    bool scrubbing() const;
    // The project changed: show the current frame again.
    void refresh();
    Micros position() const { return position_; }
    // Before / After: left half without the clip effects.
    void set_compare(bool on);
    // Where Before ends, 0..1 of the width.
    void set_compare_split(double f);
    // Monitor volume (0..1), not saved in the project.
    void set_monitor_volume(double v) { monitor_volume_ = float(v); }
    float monitor_volume() const { return monitor_volume_; }
    float meter(int channel) const { return meters_[channel & 1]; }
    // EBU R128 loudness of what has played since play started (PW4).
    Loudness loudness() const { return loudness_.result(); }
    void reset_loudness() { loudness_.reset(); }
    bool sound_ok() const { return sound_ok_; }
    std::string sound_error();
    // The playhead reached the end and playback stopped.
    bool take_ended() { return ended_.exchange(false); }

    // Called on the worker threads when a frame is ready (use a Dispatcher).
    void set_notify(std::function<void()> fn) { notify_ = std::move(fn); }
    // GUI thread: the newest frame, or empty.
    PreviewFrame take();
    PreviewStats stats();

private:
    void run();
    void audio_run(Micros start);
    void shuttle_run(Micros start, double speed);
    void stop_audio();
    void publish(PreviewFrame f);

    Project &project_;
    std::mutex &project_mutex_;
    // The worker renders from its own copy, refreshed when the revision
    // changes, so the GUI never waits for a frame to finish.
    Project snapshot_;
    std::unique_ptr<Compositor> comp_;
    std::unique_ptr<Compositor> before_;
    int comp_depth_ = 8;
    int comp_w_ = 0, comp_h_ = 0;
    std::string comp_lut_;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool quit_ = false;
    bool dirty_ = true;
    bool rebuild_ = true;
    std::atomic<long> rebuilds_{0};
    double scale_ = 0.5;
    bool compare_ = false;
    double compare_split_ = 0.5;
    std::function<std::string(const std::string &)> proxy_for_;
    std::function<std::string(const std::string &, const ConformPlan &)> conform_proxy_for_;
    std::atomic<bool> playing_{false};
    std::atomic<double> speed_{1.0};
    std::atomic<bool> uncapped_{false};
    std::atomic<bool> use_proxies_{true};
    std::atomic<bool> ended_{false};
    bool seek_pending_ = false;
    Micros seek_target_ = 0;
    std::uint64_t seek_id_ = 0;
    std::chrono::steady_clock::time_point seek_time_{};
    std::atomic<std::int64_t> last_seek_us_{0};
    std::atomic<Micros> position_{0};
    std::uint64_t play_session_ = 0;

    // Audio. One sound stream for the whole session: a new PulseAudio
    // stream can take a second or two to start, a running one resumes at
    // once. It is opened (and warmed up with a moment of silence) in the
    // background when the engine starts; only one audio thread uses it at
    // a time.
    AudioOutput out_;
    bool out_failed_ = false;
    std::thread warm_thread_;
    std::thread audio_thread_;
    std::atomic<bool> audio_stop_{false};
    std::atomic<bool> audio_running_{false};
    std::atomic<Micros> audio_clock_{0};
    std::atomic<std::int64_t> audio_clock_wall_{0};  // steady_clock us when audio_clock_ was set
    // Review-1 P7: a seek while playing is handed to the running audio
    // thread (the mixer seeks) instead of restarting it.
    std::atomic<bool> audio_seek_{false};
    std::atomic<Micros> audio_seek_to_{0};
    std::atomic<float> monitor_volume_{1.0f};
    std::atomic<float> meters_[2] = {{0.f}, {0.f}};
    LoudnessMeter loudness_;
    std::atomic<bool> sound_ok_{true};
    std::atomic<bool> shuttle_audio_{false};
    std::mutex error_mutex_;
    std::string sound_error_;

    std::mutex frame_mutex_;
    PreviewFrame latest_;
    bool has_latest_ = false;
    PreviewStats stats_;
    std::function<void()> notify_;
    std::thread thread_;
};

}  // namespace lve
