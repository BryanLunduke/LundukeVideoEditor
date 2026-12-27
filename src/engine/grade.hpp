// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// LUTs (PW1) and the primary colour grade (PW2).
//
// A clip's LUT and grade are baked together into one 33-point 3D LUT (a
// .cube file in the cache, named by a hash of the settings) and applied
// with FFmpeg's lut3d filter (tetrahedral) in full-range BT.709 RGB: 8-bit
// RGB in an 8-bit project, 16-bit RGB in a 10-bit one. One filter, the
// same in preview and export, whatever the grade contains. A LUT on its
// own is handed to lut3d as the user's file, exactly.

#include "av.hpp"
#include "timeline.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lve {

struct Lut3D {
    int size = 0;                 // points per axis
    std::vector<float> rgb;       // size^3 * 3, red fastest
    float dmin[3] = {0, 0, 0}, dmax[3] = {1, 1, 1};
    // A 1D LUT (LUT_1D_SIZE) instead: size1 points per channel.
    int size1 = 0;
    std::vector<float> table1;    // size1 * 3
    void apply(const double in[3], double out[3]) const;  // trilinear (3D) / linear (1D)
    // Tetrahedral interpolation, matching FFmpeg lut3d (preview GPU / CPU fallback).
    void apply_tetra(const double in[3], double out[3]) const;
};

// Parse an Adobe/Resolve .cube file (3D or 1D). False with a reason.
bool load_cube(const std::string &path, Lut3D &out, std::string *error);
// True when `path` is a readable .cube LUT. Empty path is treated as none.
bool lut_readable(const std::string &path, std::string *error = nullptr);
// A loaded LUT, cached by path and modification time (thread safe).
std::shared_ptr<const Lut3D> cached_cube(const std::string &path, std::string *error = nullptr);
// The LUTs held by cached_cube: the most recently used few (review-1 M3).
constexpr std::size_t kCubeCacheSize = 8;
std::size_t cube_cache_entries();

// The grade's colour transform for one full-range RGB value (0..1).
void grade_rgb(const Grade &g, const Lut3D *lut, double rgb[3]);

// Path of a baked LUT for the clip's LUT and grade, written on first use.
// "" when it changes nothing or the LUT cannot be read.
std::string bake_grade(const Grade &g, std::string *error = nullptr);

// Perf round 5B: the same 33-point bake, kept in RAM. No .cube file is written.
constexpr int kGradeLutSize = 33;
std::shared_ptr<const Lut3D> bake_lut_ram(const Grade &g, std::string *error = nullptr);
// A user .cube resampled to kGradeLutSize (1D LUTs become a 3D table).
std::shared_ptr<const Lut3D> cube_lut_ram(const std::string &path, std::string *error = nullptr);
// Apply `first`, then `second`. Either may be null (identity).
std::shared_ptr<const Lut3D> fold_lut(const Lut3D *first, const Lut3D *second);
// In-place tetrahedral grade of an RGBA, RGB, YUV420P, NV12 or 10-bit YUV frame.
bool apply_lut_frame(AVFrame *f, const Lut3D &lut);
// Combined clip grade + track LUT. Null when the clip has no look.
std::shared_ptr<const Lut3D> clip_look_lut(const Clip &c, const Track *tr);
// Combined look for a live preview composite: clip grade, track LUT,
// adjustment layers, then the output LUT. Null when two visible picture
// clips carry different grades (those stay on the CPU/export path).
std::shared_ptr<const Lut3D> preview_composite_lut(const Project &p, Micros t, const std::string &output_lut);

// libavfilter text applying a grade, or a LUT file, to a layer in the
// working format `work` (and back). "" for none.
std::string grade_filter(const Grade &g, AVPixelFormat work);
std::string lut_filter(const std::string &cube, AVPixelFormat work);

// Escape a value (a file name) for an option inside a filter graph string.
std::string graph_escape(const std::string &value);

// Monotone cubic through sorted points (with (0,0) and (1,1) added when the
// ends are missing). Used by curves.
double curve_eval(const std::vector<std::pair<double, double>> &pts, double x);

// Write a 3D LUT as a .cube file (size points per axis). Tests and tools.
bool write_cube(const std::string &path, int size, const std::function<void(double rgb[3])> &fn);

}  // namespace lve
