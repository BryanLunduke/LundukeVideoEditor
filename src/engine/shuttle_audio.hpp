// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Fix 1: sound for the source monitor's transport. Reads a file's samples
// at a playback speed: 1x is the file itself, sample for sample; 2x, 4x and
// reverse (J/K/L shuttle) resample by linear interpolation, the way tape
// shuttle sounds (pitch follows speed). Reads the file in one-second windows
// (backwards when playing in reverse), so it never seeks per block.

#include "media.hpp"

#include <cstdint>
#include <vector>

namespace lve {

class ShuttleAudio {
public:
    static constexpr int kRate = AudioSource::kRate;
    // `length`: the file's length in samples (play stops at either end).
    ShuttleAudio(SampleSource &src, std::int64_t length);

    // Play from source sample `pos` at `speed` (negative = backwards).
    void start(double pos, double speed);
    // Drop the cached one-second window so the next render re-reads the mix.
    void invalidate();
    // n stereo frames (2n floats). Past either end the rest is silence and
    // ended() turns true. Returns the frames that were real sound.
    int render(float *out, int n);
    // The source sample the next frame comes from.
    double position() const { return pos_; }
    double speed() const { return speed_; }
    bool ended() const { return ended_; }
    int reads() const { return reads_; }

private:
    void fill(std::int64_t first);

    SampleSource &src_;
    std::int64_t length_;
    double pos_ = 0, speed_ = 1;
    bool ended_ = false;
    std::vector<float> win_;  // stereo, window_ frames
    std::int64_t win_start_ = 0;
    std::int64_t win_frames_ = 0;  // valid frames in the window
    int reads_ = 0;
};

}  // namespace lve
