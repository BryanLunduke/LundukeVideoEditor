// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// FW9: dual-system sound. Line up a camera clip with a separate sound
// recorder file by cross-correlating their sound (an onset envelope at
// 1 kHz, FFT correlation, then a sub-millisecond refinement on the raw
// samples), and put the recorder's sound under the clip, linked to it.

#include "timeline.hpp"

#include <atomic>
#include <functional>
#include <string>

namespace lve {

struct SyncResult {
    bool ok = false;
    // Recorder time = camera source time + offset.
    Micros offset = 0;
    // The correlation peak over the best one more than 50 ms away: about 1
    // for no match, 2 and up for a clear one.
    double confidence = 0;
    std::string error;
};

constexpr double kMinSyncConfidence = 1.5;

// Compare the camera file's sound over source time [cam_in, cam_out) (at
// most the first 5 minutes of it) with the whole recorder file (at most
// 60 minutes). progress (0..1) and cancel may be null.
SyncResult find_sync(const std::string &camera, Micros cam_in, Micros cam_out, const std::string &recorder,
                     const std::function<void(double)> &progress = {}, const std::atomic<bool> *cancel = nullptr);

// Put the recorder's sound under video clip `video_id` at `offset` (from
// find_sync), covering as much of the clip as the recording has, and link
// it to the clip. With audio_id, that clip (already on the timeline) is
// moved and trimmed into place; otherwise a new clip of `recorder` goes on
// a free audio track (a new one if needed). The camera's own linked sound,
// if any, is unlinked and kept at 0 % volume. Clips at speeds other than
// 1x and freeze frames are refused. Returns the audio clip id, or 0 with
// `error` set and nothing changed.
int apply_sync(Project &p, int video_id, const MediaItem &recorder, Micros offset, int audio_id, std::string *error);

}  // namespace lve
