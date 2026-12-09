// SPDX-License-Identifier: GPL-3.0-or-later
#include "source_sound.hpp"

#include "../engine/shuttle_audio.hpp"

#include <glib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

namespace lve {

namespace {
std::int64_t now_us() { return g_get_monotonic_time(); }
constexpr int kRate = ShuttleAudio::kRate;
constexpr int kBlock = 1024;
}  // namespace

SourceSound::~SourceSound() { stop(); }

void SourceSound::stop() {
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    running_ = false;
}

void SourceSound::play(const std::string &path, Micros from, double speed, Micros length, bool sound) {
    stop();
    stop_ = false;
    ended_ = false;
    speed_ = speed;
    from_ = from;
    length_ = length;
    clock_ = from;
    clock_wall_ = now_us();
    running_ = true;
    thread_ = std::thread([this, path, from, speed, length, sound] { run(path, from, speed, length, sound); });
}

Micros SourceSound::clock() const {
    const std::int64_t c = clock_, w = clock_wall_;
    if (!running_ || ended_)
        return c;
    // Between blocks: carry on at the play speed (at most one block's worth).
    const std::int64_t d = std::clamp<std::int64_t>(now_us() - w, 0, 2 * kBlock * kSecond / kRate);
    return std::clamp<Micros>(c + Micros(std::llround(double(d) * speed_)), 0, length_);
}

void SourceSound::run(std::string path, Micros from, double speed, Micros length, bool sound) {
    std::unique_ptr<AudioSource> src;
    std::unique_ptr<ShuttleAudio> sh;
    const std::int64_t len = av_rescale(length, kRate, kSecond);
    if (sound) {
        try {
            src = std::make_unique<AudioSource>(path);
            sh = std::make_unique<ShuttleAudio>(*src, len);
            sh->start(double(av_rescale(from, kRate, kSecond)), speed);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "source monitor sound: %s\n", e.what());
            sh.reset();
        }
    }
    bool dev = false;
    if (sh && !out_failed_) {
        dev = out_.is_open();
        if (!dev) {
            std::string err;
            dev = out_.open(&err, "Source Monitor");
            if (!dev) {
                out_failed_ = true;
                std::fprintf(stderr, "source monitor sound: %s\n", err.c_str());
            }
        }
    }
    device_ = dev;
    const std::int64_t base = out_.written();
    const std::int64_t wall0 = now_us();
    std::vector<float> buf(std::size_t(kBlock) * 2, 0.f);
    std::int64_t written = 0;  // output frames
    // Output frames until the play runs off an end (when there's no sound
    // to render, only the clock runs).
    const double frames_left = speed > 0 ? double(len) - double(av_rescale(from, kRate, kSecond))
                                         : double(av_rescale(from, kRate, kSecond));
    const std::int64_t total = std::int64_t(std::ceil(std::max(0.0, frames_left) / std::fabs(speed)));
    bool done = false;
    while (!stop_) {
        if (sh) {
            sh->render(buf.data(), kBlock);
            const float v = volume_;
            if (v < 0.999f)
                for (float &s : buf)
                    s *= v;
        }
        if (dev && !out_.write(buf.data(), kBlock)) {
            dev = false;
            device_ = false;
        }
        written += kBlock;
        std::int64_t played;
        if (dev) {
            played = std::max<std::int64_t>(0, out_.played() - base);
        } else {
            const std::int64_t due = wall0 + av_rescale(written, kSecond, kRate);
            const std::int64_t wait = due - now_us() - 20000;
            if (wait > 0)
                std::this_thread::sleep_for(std::chrono::microseconds(wait));
            played = std::min(written, av_rescale(now_us() - wall0, kRate, kSecond));
        }
        played = std::min(played, total);
        clock_ = std::clamp<Micros>(from + Micros(std::llround(double(av_rescale(played, kSecond, kRate)) * speed)), 0, length);
        clock_wall_ = now_us();
        if (written >= total)
            done = true;
        if (done && played >= total)
            break;
    }
    if (!stop_) {
        clock_ = speed > 0 ? length : 0;
        ended_ = true;
    }
    running_ = false;
}

}  // namespace lve
