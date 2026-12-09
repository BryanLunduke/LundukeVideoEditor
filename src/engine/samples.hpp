// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Generated sample media and the sample project used by the spike CLI, the
// tests and the preview. Everything is made with FFmpeg's own test sources
// (no copyrighted media). Each picture carries a running timecode, so a
// wrong seek is visible.

#include "timeline.hpp"

#include <string>

namespace lve {

struct SampleFiles {
    std::string a, b, music, logo;
};

// Writes sample-a.mp4, sample-b.mp4 (1080p30 H.264 + AAC, 2 s GOP),
// music.m4a and logo.png into dir. `seconds` is the length of A and B.
SampleFiles make_samples(const std::string &dir, double seconds, bool verbose);

// 960x540 all-intra proxy, made by decoding `src` (no audio).
double make_proxy(const std::string &src, const std::string &dst);

SampleFiles sample_files(const std::string &dir);

// The sample project, `length` seconds long (30 by default):
//   T2 Titles  : two text overlays
//   T1 Logo    : image overlay for the whole length
//   V2 Video 2 : picture-in-picture from sample B
//   V1 Video 1 : sample A then sample B
//   A1 Audio 1 : A and B audio, unlinked from the video for a J-cut
//   A2 Music   : music at 35 %
Project sample_project(const std::string &dir, double length = 30.0);

// A demo project for screenshots and trying the editor: a few generated
// clips (no copyrighted media), a logo, a title card and music, cut into a
// short "desk tour" with titles, a crossfade, effects and a J-cut. Writes the
// media and "<dir>/Desk Tour.lve"; returns the project path.
std::string make_demo(const std::string &dir, bool verbose);

}  // namespace lve
