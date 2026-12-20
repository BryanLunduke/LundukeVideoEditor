// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Motion tracking: follow a rectangle on a video clip by template / block
// matching, off the UI thread, then bake the path as X/Y keyframes on a
// title or image overlay so it follows the subject.

#include "media.hpp"
#include "timeline.hpp"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace lve {

struct TrackBox {
    int x = 0, y = 0, w = 32, h = 32;  // source pixels
};

struct TrackSample {
    Micros t = 0;  // timeline time
    double x = 0, y = 0;  // centre of the tracked box, project pixels
};

struct TrackRequest {
    std::string path;
    Micros clip_start = 0;
    Micros clip_in = 0;
    Micros clip_out = 0;
    double speed = 1.0;
    TrackBox box;
    int project_w = 1920;
    int project_h = 1080;
    int source_w = 0;  // 0 = read from the file
    int source_h = 0;
    int step_frames = 1;
    double fps = 30;
};

struct TrackResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::vector<TrackSample> samples;
};

// Template match on decoded frames. `progress` gets 0..1; return false to
// cancel. `stop` is also watched.
TrackResult track_region(const TrackRequest &req, const std::function<bool(double)> &progress = {},
                         std::atomic<bool> *stop = nullptr);

// Replace the overlay's x/y keys inside the tracked time range with offsets
// that follow `samples`. Keys outside [first sample, last sample] stay.
// Offsets are from the overlay's rest position so the overlay's centre
// stays on the tracked point's motion (the first sample is the origin).
void bake_track_keys(Clip &overlay, const std::vector<TrackSample> &samples);

}  // namespace lve
