// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Colour truth. Every picture layer is converted into one working space
// before it is composited: BT.709 primaries, transfer and matrix, limited
// ("TV") range, in 8-bit or 10-bit planar YUV. The conversion reads each
// file's own tags (range, matrix, primaries, transfer), so full-range phone
// and camera footage, BT.601 SD video, BT.2020 and HDR (PQ / HLG, tone
// mapped to SDR) come out the way a player shows them. Untagged files are
// guessed the way players guess: HD and larger is BT.709, SD is BT.601,
// JPEG-style pixel formats are full range. Export tags the result BT.709
// limited, which is what it now really is.

#include "av.hpp"

#include <string>

namespace lve {

// A file's colour description. Values are FFmpeg's enums.
struct ColourTags {
    AVColorSpace matrix = AVCOL_SPC_UNSPECIFIED;
    AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
    AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;
    bool operator==(const ColourTags &o) const {
        return matrix == o.matrix && range == o.range && primaries == o.primaries && trc == o.trc;
    }
};

// Fill in what the file left unspecified, the way players do.
ColourTags resolve_colour(ColourTags tags, int width, int height, AVPixelFormat fmt);

// Apply an "Interpret footage" override (Interpret::space / range codes,
// 0 = keep) to resolved tags.
ColourTags interpret_colour(ColourTags resolved, int space, int range);

// Families the conversion cares about.
enum class Gamut { Rec709, Rec2020, P3 };
enum class Transfer { SDR, PQ, HLG };
Gamut gamut_of(const ColourTags &t);
Transfer transfer_of(const ColourTags &t);
bool is_full_range(const ColourTags &t);

// FFmpeg filter option names ("bt709", "bt470bg", ...).
const char *matrix_opt(AVColorSpace m);  // scale / colorspace filter names

// The working space's pixel format for a bit depth (8 or 10) and chroma
// (420, 422, 444): yuv420p, yuv420p10le, yuv422p10le, ...
AVPixelFormat working_format(int depth, int chroma);
// The same with an alpha plane (stills over the composite).
AVPixelFormat working_alpha_format(int depth, int chroma);
// overlay's format= option for the working format ("yuv420", "yuv420p10", ...).
const char *overlay_format(int depth, int chroma);

// Filter text that turns a layer, already scaled to its size with
// `range_args(tags)` in the scale filter (so it is limited range), into the
// working space. Empty when nothing is needed (BT.709 SDR sources).
// `work` is the working pixel format.
std::string to_working(const ColourTags &resolved, AVPixelFormat work);
// in_range=...:out_range=tv for the layer's scale filter.
std::string range_args(const ColourTags &resolved);

// Working space -> full-range RGB for the screen, scopes and image files:
// "scale=in_color_matrix=bt709:in_range=tv:out_range=pc".
std::string working_to_rgb(bool fast = false);
// Full-range RGB (stills, text, PNG titles) -> the working space.
std::string rgb_to_working();

// A short label for the inspector: "BT.709 · limited", "BT.601 · full",
// "BT.2020 PQ (HDR) · limited".
std::string colour_label(const ColourTags &resolved);

}  // namespace lve
