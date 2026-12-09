// SPDX-License-Identifier: GPL-3.0-or-later
// Fix 1: the source monitor's sound. ShuttleAudio gives the file's own
// samples at 1x and follows 2x / reverse; SourceSound keeps the time the
// picture follows (here without a sound server: by the wall clock, at the
// play speed) and stops at either end.

#include "../src/engine/shuttle_audio.hpp"
#include "../src/preview/source_sound.hpp"
#include "check.hpp"

#include <glib.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace lve;

namespace {

// Sample i is i (left) and -i (right), scaled.
struct Ramp : SampleSource {
    std::int64_t len;
    int reads = 0;
    explicit Ramp(std::int64_t n) : len(n) {}
    static float v(std::int64_t i) { return float(i) / 1e6f; }
    void read_samples(std::int64_t s, int n, float *out) override {
        ++reads;
        for (int k = 0; k < n; ++k) {
            const std::int64_t i = s + k;
            const float x = i >= 0 && i < len ? v(i) : 0.f;
            out[2 * k] = x;
            out[2 * k + 1] = -x;
        }
    }
};

void write_wav(const std::string &path, int seconds) {
    const int rate = 48000, n = rate * seconds;
    FILE *f = std::fopen(path.c_str(), "wb");
    auto u32 = [&](std::uint32_t x) { std::fwrite(&x, 4, 1, f); };
    auto u16 = [&](std::uint16_t x) { std::fwrite(&x, 2, 1, f); };
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + n * 4);
    std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16);
    u16(1);
    u16(2);
    u32(rate);
    u32(rate * 4);
    u16(4);
    u16(16);
    std::fwrite("data", 1, 4, f);
    u32(n * 4);
    for (int i = 0; i < n; ++i) {
        const std::int16_t s = std::int16_t(8000 * std::sin(2 * M_PI * 440 * i / rate));
        std::fwrite(&s, 2, 1, f);
        std::fwrite(&s, 2, 1, f);
    }
    std::fclose(f);
}

Micros run_for(SourceSound &s, int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return s.clock();
}

}  // namespace

int main() {
    // ---- ShuttleAudio
    {
        Ramp r(200000);
        ShuttleAudio sh(r, r.len);
        std::vector<float> b(2 * 1024);
        sh.start(1000, 1.0);
        bool exact = true;
        for (int blk = 0; blk < 60; ++blk) {
            CHECK(sh.render(b.data(), 1024) == 1024);
            for (int k = 0; k < 1024; ++k) {
                const std::int64_t i = 1000 + blk * 1024 + k;
                exact &= b[2 * k] == Ramp::v(i) && b[2 * k + 1] == -Ramp::v(i);
            }
        }
        CHECK(exact);  // 1x: the file's samples, untouched
        CHECK(sh.position() == 1000 + 60 * 1024);
        CHECK(r.reads <= 3);  // read in windows, not per block
        // 2x: every other sample.
        sh.start(5000, 2.0);
        sh.render(b.data(), 1024);
        CHECK(std::fabs(b[0] - Ramp::v(5000)) < 1e-9f && std::fabs(b[2 * 100] - Ramp::v(5200)) < 1e-9f);
        CHECK(sh.position() == 5000 + 2048);
        // Reverse, and half way between samples.
        sh.start(100000.5, -1.0);
        sh.render(b.data(), 1024);
        CHECK(std::fabs(b[0] - (Ramp::v(100000) + Ramp::v(100001)) / 2) < 1e-6f);
        CHECK(std::fabs(b[2 * 1000] - (Ramp::v(99000) + Ramp::v(99001)) / 2) < 1e-6f);
        CHECK(b[2 * 1000] < b[0]);
        const int rd = r.reads;
        for (int i = 0; i < 40; ++i)
            sh.render(b.data(), 1024);
        CHECK(r.reads - rd <= 2);  // backwards in one-second windows too
        // Off the start in reverse: silence and ended.
        sh.start(500, -4.0);
        const int real = sh.render(b.data(), 1024);
        CHECK(real == 126 && sh.ended() && b[2 * 200] == 0.f);
        // Off the end forward.
        sh.start(r.len - 300, 1.0);
        CHECK(sh.render(b.data(), 1024) == 300 && sh.ended() && sh.position() == r.len);
    }

    // ---- SourceSound with no sound server: the wall clock at play speed.
    setenv("PULSE_SERVER", "unix:/nonexistent-lve-test/native", 1);
    char tmpl[] = "/tmp/lve-srcsound-XXXXXX";
    const std::string dir = mkdtemp(tmpl);
    const std::string wav = dir + "/tone.wav";
    write_wav(wav, 3);
    {
        SourceSound s;
        const Micros len = 3 * kSecond;
        s.play(wav, kSecond / 2, 1.0, len, true);
        const Micros t = run_for(s, 400);
        std::fprintf(stderr, "1x after 400 ms: %.3f s\n", t / 1e6);
        CHECK(s.running() && !s.device());
        CHECK(std::llabs(t - (kSecond / 2 + 400000)) < 60000);
        s.play(wav, kSecond / 2, 2.0, len, true);
        const Micros t2 = run_for(s, 400);
        std::fprintf(stderr, "2x after 400 ms: %.3f s\n", t2 / 1e6);
        CHECK(std::llabs(t2 - (kSecond / 2 + 800000)) < 100000);
        s.play(wav, 2 * kSecond, -1.0, len, true);
        const Micros t3 = run_for(s, 400);
        std::fprintf(stderr, "-1x after 400 ms: %.3f s\n", t3 / 1e6);
        CHECK(std::llabs(t3 - (2 * kSecond - 400000)) < 60000);
        // Runs off the start: stops at 0.
        s.play(wav, 300000, -4.0, len, true);
        run_for(s, 250);
        for (int i = 0; i < 50 && s.running(); ++i)
            run_for(s, 10);
        CHECK(s.ended() && !s.running() && s.clock() == 0);
        // Off the end at 4x: stops at the length.
        s.play(wav, len - 400000, 4.0, len, true);
        run_for(s, 150);
        for (int i = 0; i < 50 && s.running(); ++i)
            run_for(s, 10);
        CHECK(s.ended() && s.clock() == len);
        // No audio stream (a silent clip): the clock still runs.
        s.play(wav, 0, 1.0, len, false);
        CHECK(run_for(s, 200) > 120000);
        s.stop();
        CHECK(!s.running());
    }
    std::remove(wav.c_str());
    rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
