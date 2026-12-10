// SPDX-License-Identifier: GPL-3.0-or-later
// Preview frame clock (review-1 B3): over an hour of playback at common
// rates the picture shows the frame the sound clock is in, never one behind
// and never drifting.

#include "../src/preview/frame_clock.hpp"
#include "check.hpp"

#include <cstdlib>

using namespace lve;

// The frame whose exact (rational) start is at or before NOW.
static std::int64_t exact_frame(const Project &p, Micros now) {
    return std::int64_t((__int128)now * p.fps_num / ((__int128)kSecond * p.fps_den));
}

int main() {
    const struct {
        int num, den;
    } rates[] = {{30000, 1001}, {60000, 1001}, {30, 1}, {24000, 1001}, {25, 1}, {24, 1}, {60, 1}};
    for (auto r : rates) {
        Project p;
        p.fps_num = r.num;
        p.fps_den = r.den;
        const Micros hour = 3600 * kSecond;
        const std::int64_t frames = exact_frame(p, hour);
        int behind = 0, ahead = 0, off_grid = 0;
        std::int64_t last = -1;
        int repeats = 0;
        for (std::int64_t j = 0; j <= frames; ++j) {
            // The middle of frame j, by the exact clock.
            const Micros mid = Micros(((__int128)(2 * j + 1) * kSecond * p.fps_den) / (2 * p.fps_num));
            const std::int64_t k = preview_frame_at(p, mid);
            const std::int64_t want = exact_frame(p, mid);
            if (k < want)
                ++behind;
            if (k > want)
                ++ahead;
            // The time shown is on the export's frame grid and maps back.
            const Micros t = preview_frame_time(p, k);
            if (preview_frame_at(p, t) != k || t > mid || preview_frame_time(p, k + 1) <= mid)
                ++off_grid;
            if (k == last)
                ++repeats;
            last = k;
        }
        if (behind || ahead || off_grid || repeats)
            std::fprintf(stderr, "%d/%d: behind %d ahead %d off-grid %d repeats %d\n", r.num, r.den, behind, ahead,
                         off_grid, repeats);
        CHECK(behind == 0);
        CHECK(ahead == 0);
        CHECK(off_grid == 0);
        CHECK(repeats == 0);
        // The very start of each frame (to the microsecond) also shows it.
        for (std::int64_t j = 0; j <= frames; j += 997) {
            const Micros start = preview_frame_time(p, j);
            CHECK(preview_frame_at(p, start) == j);
            CHECK(j == 0 || preview_frame_at(p, start - 2) == j - 1);
        }
    }
    CHECK(preview_frame_at(Project{}, -5) == -1);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
