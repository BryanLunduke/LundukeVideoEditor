// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The effects a clip can carry, their parameters, and how each becomes
// libavfilter text (video) or a few lines of DSP (audio). One list for the
// inspector, the project file and the engine.

#include "av.hpp"
#include "timeline.hpp"

#include <string>
#include <vector>

namespace lve {

struct EffectParam {
    std::string key;
    std::string label;
    double min = 0, max = 1, def = 0, step = 0.01;
    std::string unit;  // shown after the value: "%", "dB", "s", ...
    int digits = 2;
};

struct EffectInfo {
    std::string type;
    std::string name;
    bool audio = false;
    std::vector<EffectParam> params;
};

const std::vector<EffectInfo> &effect_catalog();
const EffectInfo *effect_info(const std::string &type);
Effect make_effect(const std::string &type);
double effect_value(const Effect &e, const std::string &key);

// Filter text for a video effect, applied after the layer is scaled to
// `w`x`h` (preview scale `scale`). Empty when the effect does nothing.
// Crop and fade are not filters (crop is placement, fade is opacity).
std::string video_filter(const Effect &e, double scale, int w, int h, const Clip *clip = nullptr, bool preview = false);
// True when this clip keys out a colour (needs an alpha plane to show lower tracks).
bool clip_chroma(const Clip &c);
// CPU / export fast paths used instead of chromakey+despill and geq scanlines.
bool apply_chroma_yuva(AVFrame *f, const Effect &e);
void apply_crt_scanlines(AVFrame *f, double scan);
double clip_crt_scan(const Clip &c);
// Vertical / portrait fill: blurred cover behind a fitted sharp picture.
bool clip_blurfill(const Clip &c);
double clip_blurfill_sigma(const Clip &c, double scale);
// True when a libavfilter of this name is linked in.
bool filter_available(const char *name);
// Peak of a clip's audio in 0..1+ (linear), reading the file off the UI thread.
double clip_audio_peak(const Clip &c);
// Gain that brings `peak` to about -1 dBFS, clamped to the clip volume range.
double normalize_gain_for_peak(double peak);
// The crop of a clip as fractions of the source: left, top, right, bottom.
struct CropBox {
    double l = 0, t = 0, r = 0, b = 0;
    bool any() const { return l > 0 || t > 0 || r > 0 || b > 0; }
};
CropBox clip_crop(const Clip &c);
// A key that changes when a clip's effects change the filter graph.
std::string effects_key(const Clip &c);

// Audio: gain (linear) of a clip's fades at source-relative clip time.
double audio_fade_gain(const Clip &c, Micros t_in_clip);
double audio_gain_db(const Clip &c);  // the "volume" effect, in dB

}  // namespace lve
