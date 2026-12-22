// SPDX-License-Identifier: GPL-3.0-or-later
#include "shuttle_audio.hpp"

#include <algorithm>
#include <cmath>

namespace lve {

namespace {
constexpr std::int64_t kWindow = AudioSource::kRate;  // one second
}

ShuttleAudio::ShuttleAudio(SampleSource &src, std::int64_t length) : src_(src), length_(std::max<std::int64_t>(0, length)) {}

void ShuttleAudio::start(double pos, double speed) {
    pos_ = std::clamp(pos, 0.0, double(length_));
    speed_ = speed == 0 ? 1.0 : speed;
    ended_ = false;
    invalidate();
}

void ShuttleAudio::invalidate() {
    win_frames_ = 0;
}

void ShuttleAudio::fill(std::int64_t first) {
    // Forward: the window starts at the sample wanted; backward: it ends there.
    std::int64_t s = speed_ >= 0 ? first : first + 2 - kWindow;
    s = std::clamp<std::int64_t>(s, 0, std::max<std::int64_t>(0, length_ - 1));
    const std::int64_t n = std::min<std::int64_t>(kWindow, length_ - s);
    win_.resize(std::size_t(kWindow) * 2);
    if (n > 0)
        src_.read_samples(s, int(n), win_.data());
    win_start_ = s;
    win_frames_ = std::max<std::int64_t>(0, n);
    ++reads_;
}

int ShuttleAudio::render(float *out, int n) {
    int real = 0;
    // 1x from a whole sample: the file's own samples, no interpolation.
    const bool exact = speed_ == 1.0 && pos_ == std::floor(pos_);
    for (int i = 0; i < n; ++i) {
        const double p = pos_;
        if (ended_ || p < 0 || p > double(length_ - 1)) {
            ended_ = true;
            out[2 * i] = out[2 * i + 1] = 0.f;
            continue;
        }
        const std::int64_t a = std::int64_t(std::floor(p));
        const std::int64_t b = std::min(a + 1, length_ - 1);
        if (a < win_start_ || b >= win_start_ + win_frames_ || win_frames_ == 0)
            fill(a);
        if (a < win_start_ || b >= win_start_ + win_frames_) {
            ended_ = true;
            out[2 * i] = out[2 * i + 1] = 0.f;
            continue;
        }
        const float *fa = &win_[std::size_t(a - win_start_) * 2];
        if (exact) {
            out[2 * i] = fa[0];
            out[2 * i + 1] = fa[1];
        } else {
            const float *fb = &win_[std::size_t(b - win_start_) * 2];
            const float t = float(p - double(a));
            out[2 * i] = fa[0] + (fb[0] - fa[0]) * t;
            out[2 * i + 1] = fa[1] + (fb[1] - fa[1]) * t;
        }
        ++real;
        pos_ = exact ? double(a + 1) : p + speed_;
        if (speed_ < 0 && pos_ < 0) {
            pos_ = 0;
            ended_ = true;
        } else if (pos_ >= double(length_)) {
            pos_ = double(length_);
            ended_ = true;
        }
    }
    return real;
}

}  // namespace lve
