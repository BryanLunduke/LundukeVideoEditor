// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Export runs the timeline through the same Compositor and AudioMixer the
// preview uses, into the chosen format. It writes to a hidden temporary file
// next to the target and renames it at the end, so a cancelled or failed
// export never leaves half a file or damages an older one.

#include "captions.hpp"
#include "loudness.hpp"
#include "timeline.hpp"
#include "writer.hpp"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace lve {

// Captions: 0 burn them into the picture (as before), 1 mux a soft
// subtitle stream, 2 both, 3 leave them out.
enum class CaptionExport { Burn = 0, Soft = 1, Both = 2, None = 3 };

struct ExportSettings {
    std::string path;
    bool video = true;
    bool audio = true;
    int width = 0, height = 0;  // 0 = project size; the project's aspect is kept
    int fps_num = 0, fps_den = 1;  // 0 = project rate
    std::string video_codec = "libx264";
    std::string audio_codec = "aac";
    std::string speed = "veryfast";  // x264 preset name (see WriterOptions)
    std::string profile;             // encoder profile (ProRes / DNxHR, see WriterOptions)
    // Encoder pixel format ("" = yuv420p). 10-bit and 4:2:2 / 4:4:4 formats
    // composite in that precision and chroma (FW4).
    std::string pix_fmt;
    // Output LUT on the whole picture (PW1). Starts as the project's.
    std::string lut;
    bool lut_from_project = true;  // use Project::output_lut when lut is empty
    int crf = 20;
    int audio_bitrate = 192000;
    bool loudnorm = false;  // to -14 LUFS (YouTube); same as loudness_target = -14
    // PW4: two-pass loudness normalisation to this integrated level (LUFS),
    // 0 = off, with peaks kept under true_peak dBTP. The result is measured.
    double loudness_target = 0;
    double true_peak = -1.0;
    Micros start = 0;
    Micros end = -1;  // -1 = project end
    // Perf round 1 (item 3): render workers (each with its own compositor)
    // feeding the encoder in order. 0 = automatic (one render thread beside
    // the encoder, two when frames are slow to render), 1 = the single loop
    // of earlier versions, 2..8 = that many workers.
    int render_threads = 0;
    // Captions: burn them into the picture (the default, as before), mux a
    // soft subtitle stream, both, or leave them out.
    CaptionExport captions = CaptionExport::Burn;
    // Timeline markers as container chapters (MP4 / MOV / MKV). On unless
    // the dialog turns it off; ignored when there are no markers.
    bool chapters = true;
    // Called after each frame (or audio block) with 0..1; return false to cancel.
    std::function<bool(double)> progress;
};

struct ExportPreset {
    std::string id;
    std::string name;
    std::string detail;  // "H.264 + AAC · MP4 · 12 Mbit/s"
    std::string ext;     // default file extension
};

const std::vector<ExportPreset> &export_presets();
// Is this an image sequence codec (png, tiff)? The path names the first
// file ("shot.png"); frames are written as shot_000001.png ... beside it,
// and the sound (if any) as shot.wav.
bool is_sequence_codec(const std::string &codec);
// The file pattern a sequence export writes ("dir/shot_%06d.png").
std::string sequence_pattern(const std::string &path);
// Frame n of that sequence ("dir/shot_000001.png"). n starts at 1.
std::string sequence_frame_file(const std::string &path, int n);
// The pixel format an export composites to when pix_fmt is "".
AVPixelFormat export_pix_fmt(const ExportSettings &s);
// Settings for a preset (path left empty). Unknown ids give YouTube 1080p.
ExportSettings preset_settings(const std::string &id);
// Rough size of the result, for the dialog.
double estimate_bytes(const Project &project, const ExportSettings &s);

// The working precision and chroma an export composites in.
void export_working_space(const Project &project, const ExportSettings &s, int &depth, int &chroma);

struct ExportResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    long frames = 0;
    double seconds_of_video = 0;
    double wall_seconds = 0;
    double realtime_factor = 0;  // seconds_of_video / wall_seconds
    int graphs_built = 0;
    std::string video_codec;  // the encoder used (item 15: after any fallback)
    bool smart_copy = false;     // round 4: video packets were stream-copied
    bool partial_smart = false;  // round 5C: boundary GOPs re-encoded, middle copied
    bool audio_copy = false;     // round 5C: AAC packets were stream-copied
    int width = 0, height = 0;
    // PW4: the mix as measured before (when normalising) and as written.
    Loudness loudness_before, loudness_after;
};

// How many render workers export_project() will use for this many frames
// (-1: automatic, decided by timing a few frames).
int export_render_threads(const ExportSettings &s, std::int64_t frames);
// Contiguous [from, to) frame ranges, one per worker (round 2).
std::vector<std::pair<std::int64_t, std::int64_t>> export_ranges(const Project &project, Micros start, Micros end,
                                                                int fps_num, int fps_den, std::int64_t count,
                                                                int workers);

// Path of project media that this export would replace, or empty.
std::string export_media_conflict(const Project &project, const ExportSettings &settings);

// Never throws; failures are in the result.
ExportResult export_project(const Project &project, const ExportSettings &settings);

// Round 5C: cached keyframe probe (path + mtime + size). Same answer as the
// eligibility check used by smart-copy.
bool cached_keyframe_at(const std::string &path, Micros t);
void clear_source_probe_cache();

// The spike's options, kept for lve-spike and the engine test.
struct ExportOptions {
    std::string path;
    std::string x264_preset = "veryfast";
    int crf = 20;
    int audio_bitrate = 192000;
    Micros start = 0;
    Micros end = -1;
    std::function<bool(double)> progress;
};
ExportResult export_project(const Project &project, const ExportOptions &options);

}  // namespace lve
