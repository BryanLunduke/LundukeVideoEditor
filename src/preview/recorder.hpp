// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Voice-over recording: sound from an input device (the default PulseAudio
// / PipeWire source on LCOS, through libavdevice) written to a 48 kHz
// stereo WAV file on a background thread, with a level for the meter.

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace lve {

class Recorder {
public:
    struct Options {
        std::string format = "pulse";   // libavdevice input ("lavfi" in tests)
        std::string device = "default";  // the default microphone
        std::string path;                // the .wav to write
    };
    Recorder() = default;
    ~Recorder();
    Recorder(const Recorder &) = delete;
    Recorder &operator=(const Recorder &) = delete;

    // Opens the device (errors come back here) and starts recording.
    bool start(const Options &options, std::string *error);
    // Stops and finishes the file. Returns false if nothing usable was recorded.
    bool stop(std::string *error = nullptr);
    bool running() const { return running_; }
    double seconds() const { return double(samples_.load()) / 48000.0; }
    // Peak level since the last call, 0..1.
    float take_level();

private:
    void run();
    struct Impl;
    Impl *impl_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false}, stop_{false};
    std::atomic<long long> samples_{0};
    std::atomic<float> level_{0};
    std::mutex error_mutex_;
    std::string error_;
};

}  // namespace lve
