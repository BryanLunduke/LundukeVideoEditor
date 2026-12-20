// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Captions: SubRip (.srt) and WebVTT (.vtt) files in and out, and the captions track.
// A caption is a text clip on a captions track (see Track::captions); the
// compositor draws it in the track's caption style, so the preview and the
// burned-in export look the same.

#include "timeline.hpp"

#include <string>
#include <vector>

namespace lve {

struct Cue {
    Micros start = 0, end = 0;
    std::string text;  // lines separated by \n
};

// Reads SubRip text (UTF-8, with or without a byte order mark, CRLF or LF).
// Simple tags (<i>, <b>, <font ...>, {\an8}) are dropped. Cues that cannot
// be read are skipped; `skipped` counts them. Sorted by start.
std::vector<Cue> parse_srt(const std::string &text, int *skipped = nullptr);
std::string write_srt(const std::vector<Cue> &cues);
std::string srt_time(Micros t);  // 00:01:02,345

// WebVTT: "WEBVTT" header, '.' before the milliseconds, optional hours.
std::vector<Cue> parse_vtt(const std::string &text, int *skipped = nullptr);
std::string write_vtt(const std::vector<Cue> &cues);
std::string vtt_time(Micros t);  // 00:01:02.345
// .vtt / WEBVTT header -> parse_vtt, otherwise parse_srt.
std::vector<Cue> parse_captions(const std::string &text, const std::string &path = "", int *skipped = nullptr);

// The first captions track, or 0.
int caption_track(const Project &project);
// Adds the cues as captions, `offset` later, on the captions track (made if
// there is none and there is room). Overlapping cues are shortened so
// each ends where the next starts. Returns how many were added; -1 if no
// captions track could be made.
int import_captions(Project &project, const std::vector<Cue> &cues, Micros offset = 0);
// The captions on a track (the first captions track if 0), in order.
std::vector<Cue> caption_cues(const Project &project, int track_id = 0);
// A new caption clip (2.5 s long unless `length` is given).
Clip make_caption(const std::string &text, Micros start, Micros length = 2500000);

}  // namespace lve
