// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Fix 1: the source monitor's sound. Plays one file from a source time at a
// shuttle speed (1x, 2x, 4x, reverse) on its own thread and output stream,
// and reports the source time being heard, which the monitor's picture
// follows. With no sound server it keeps time by the wall clock.

#include "audio_output.hpp"
#include "../engine/av.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace lve {

class SourceSound {
public:
    SourceSound() = default;
    ~SourceSound();
    SourceSound(const SourceSound &) = delete;
    SourceSound &operator=(const SourceSound &) = delete;

    // Play `path` (length `length`) from source time `from` at `speed`.
    // `sound` false: no audio stream, keep time only.
    void play(const std::string &path, Micros from, double speed, Micros length, bool sound);
    void stop();
    bool running() const { return running_; }
    // Ran off the start or the end.
    bool ended() const { return ended_; }
    // The source time heard now.
    Micros clock() const;
    double speed() const { return speed_; }
    // Sound actually reaching a device (false: wall-clock timing only).
    bool device() const { return device_; }
    void set_volume(float v) { volume_ = v; }

private:
    void run(std::string path, Micros from, double speed, Micros length, bool sound);

    AudioOutput out_;
    bool out_failed_ = false;
    std::thread thread_;
    std::atomic<bool> stop_{false}, running_{false}, ended_{false}, device_{false};
    std::atomic<float> volume_{1.f};
    std::atomic<double> speed_{1.0};
    std::atomic<std::int64_t> clock_{0}, clock_wall_{0};
    Micros from_ = 0, length_ = 0;
};

}  // namespace lve
