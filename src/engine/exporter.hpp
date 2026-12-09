// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Export runs the timeline through the same Compositor and AudioMixer the
// preview uses (scale 1.0, yuv420p out) into H.264 + AAC in MP4.

#include "timeline.hpp"
#include "writer.hpp"

#include <functional>
#include <string>

namespace lve {

struct ExportOptions {
    std::string path;
    std::string x264_preset = "veryfast";
    int crf = 20;
    int audio_bitrate = 192000;
    Micros start = 0;
    Micros end = -1;  // -1 = project end
    // Called after each video frame with 0..1; return false to cancel.
    std::function<bool(double)> progress;
};

struct ExportResult {
    bool cancelled = false;
    long frames = 0;
    double seconds_of_video = 0;
    double wall_seconds = 0;
    double realtime_factor = 0;  // seconds_of_video / wall_seconds
    int graphs_built = 0;
};

ExportResult export_project(const Project &project, const ExportOptions &options);

}  // namespace lve
