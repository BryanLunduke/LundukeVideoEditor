// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Loudness (PW4): EBU R128 / ITU-R BS.1770 measurement through FFmpeg's
// ebur128 filter, a live meter for the preview, and the two-pass export
// normalisation (measure, then a fixed gain and a true-peak limiter).

#include "av.hpp"
#include "timeline.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

namespace lve {

struct Loudness {
    bool valid = false;
    double integrated = -70;  // LUFS (-70 = silence)
    double momentary = -70;   // LUFS, last 400 ms
    double short_term = -70;  // LUFS, last 3 s
    double range = 0;         // LRA, LU
    double true_peak = -144;  // dBTP, the highest so far
    double max_momentary = -70, max_short_term = -70;
};

// Delivery targets.
struct LoudnessTarget {
    const char *id;
    const char *label;
    double lufs;
    double true_peak;  // dBTP ceiling
};
const LoudnessTarget *loudness_targets(int &count);
// The target for an integrated level (-23, -24, -16, -14), or nullptr.
const LoudnessTarget *loudness_target_for(double lufs);

class LoudnessMeter {
public:
    explicit LoudnessMeter(int sample_rate = 48000);
    ~LoudnessMeter();
    LoudnessMeter(const LoudnessMeter &) = delete;
    LoudnessMeter &operator=(const LoudnessMeter &) = delete;
    // Stereo audio in any sample format. Thread safe with result().
    void feed(const AVFrame *frame);
    // Interleaved float stereo.
    void feed(const float *stereo, int samples);
    Loudness result() const;
    void reset();

private:
    void build();
    void pull();
    int rate_;
    mutable std::mutex m_;
    AVFilterGraph *graph_ = nullptr;
    AVFilterContext *in_ = nullptr, *out_ = nullptr;
    AVSampleFormat fmt_ = AV_SAMPLE_FMT_NONE;
    std::int64_t pts_ = 0;
    Loudness last_;
};

// Measure a stretch of the timeline's mix (no video). Returns invalid on
// failure or when progress returns false.
// `post` is filter text after the mix (to measure a normalised result).
Loudness measure_project(const Project &project, Micros start, Micros end,
                         const std::function<bool(double)> &progress = {}, const std::string &post = {});

// The filter text that brings `measured` to `target` LUFS without going
// over `ceiling` dBTP: a fixed gain, and a limiter only when the gain would
// push the peaks over. "" when nothing needs doing (within 0.05 LU).
// `extra` dB is added to the gain (the export's correction pass).
std::string loudness_filter(const Loudness &measured, double target, double ceiling, double extra = 0);

// "−14.0 LUFS · −1.2 dBTP · LRA 6.1 LU"
std::string loudness_summary(const Loudness &l);

}  // namespace lve
