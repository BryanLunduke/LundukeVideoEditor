// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// FW5: hand the edit to other programs. CMX 3600 EDL (one file per track,
// and import), Final Cut Pro XML (FCPXML 1.9) and OpenTimelineIO (.otio).
// Cuts, transitions, speed, freeze frames, markers and the track layout
// travel; effects, grades, titles and keyframes don't (as in every editor).
// Source timecode is counted from the start of each file.

#include "timeline.hpp"

#include <string>
#include <vector>

namespace lve {

// One track as a CMX 3600 EDL (record timecode from 01:00:00:00). Text and
// adjustment clips are left out (noted in a comment). With markers, the
// project's markers are written as locators. Nested sequences are flattened:
// each one becomes the clips it shows (top full-frame picture layer, first
// sound track), with their own files and source timecode.
std::string export_edl(const Project &p, int track_id, const std::string &title, bool markers);

// The tracks worth an EDL each: picture and sound tracks with media clips.
std::vector<int> edl_tracks(const Project &p);

// Nested sequences: FCPXML compound clips (a <media> holding the sequence,
// used through <ref-clip>); OTIO a Stack of the sequence's tracks.
std::string export_fcpxml(const Project &p, const std::string &name);
std::string export_otio(const Project &p, const std::string &name);

struct EdlReport {
    int clips = 0;     // clips added
    int missing = 0;   // of those, media not found (added offline)
    int skipped = 0;   // events that couldn't be used
    std::vector<int> tracks;  // tracks added
    std::string error;        // set when nothing was imported
};

// Read a CMX 3600 EDL into new tracks of p, record start at timeline 0.
// Media is found from "* SOURCE FILE:" comments, then by clip name in the
// bin, then by clip name next to the EDL. All or nothing. Never throws.
bool import_edl(Project &p, const std::string &text, const std::string &edl_dir, EdlReport &report);

// Timecode helpers (nominal integer rate, e.g. 30 for 29.97; drop frame
// for 29.97 and 59.94 with drop).
std::string frames_to_tc(long long frames, int rate, bool drop = false);
long long tc_to_frames(const std::string &tc, int rate, bool drop);

}  // namespace lve
