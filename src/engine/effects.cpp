// SPDX-License-Identifier: GPL-3.0-or-later

#include "effects.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lve {

const std::vector<EffectInfo> &effect_catalog() {
    static const std::vector<EffectInfo> list = {
        // Video.
        {"brightness", "Brightness / Contrast", false,
         {{"brightness", "Brightness", -100, 100, 0, 1, "", 0}, {"contrast", "Contrast", 0.2, 3, 1, 0.01, "", 2}}},
        {"colour", "Colour", false,
         {{"saturation", "Saturation", 0, 300, 100, 1, "%", 0},
          {"hue", "Hue", -180, 180, 0, 1, "\u00b0", 0},
          {"warmth", "Warmth", -100, 100, 0, 1, "", 0}}},
        {"blur", "Blur", false, {{"amount", "Amount", 0, 40, 6, 0.5, "px", 1}}},
        {"sharpen", "Sharpen", false, {{"amount", "Amount", 0, 3, 0.8, 0.05, "", 2}}},
        {"vignette", "Vignette", false, {{"strength", "Strength", 0, 100, 35, 1, "%", 0}}},
        {"bw", "Black & White", false, {{"amount", "Amount", 0, 100, 100, 1, "%", 0}}},
        {"sepia", "Sepia", false, {{"amount", "Amount", 0, 100, 80, 1, "%", 0}}},
        {"crop", "Crop", false,
         {{"left", "Left", 0, 45, 0, 0.5, "%", 1},
          {"right", "Right", 0, 45, 0, 0.5, "%", 1},
          {"top", "Top", 0, 45, 0, 0.5, "%", 1},
          {"bottom", "Bottom", 0, 45, 0, 0.5, "%", 1}}},
        {"fade", "Fade in / out", false,
         {{"in", "Fade in", 0, 10, 1, 0.1, "s", 1}, {"out", "Fade out", 0, 10, 1, 0.1, "s", 1}}},
        // Audio.
        {"volume", "Volume", true, {{"gain", "Gain", -24, 24, 0, 0.5, "dB", 1}}},
        {"afade", "Fade in / out", true,
         {{"in", "Fade in", 0, 10, 1, 0.1, "s", 1}, {"out", "Fade out", 0, 10, 1, 0.1, "s", 1}}},
        {"eq", "Equalizer", true,
         {{"bass", "Bass", -12, 12, 0, 0.5, "dB", 1},
          {"mid", "Mid", -12, 12, 0, 0.5, "dB", 1},
          {"treble", "Treble", -12, 12, 0, 0.5, "dB", 1}}},
        {"denoise", "Noise reduction", true, {{"amount", "Amount", 1, 40, 12, 1, "dB", 0}}},
    };
    return list;
}

const EffectInfo *effect_info(const std::string &type) {
    for (const auto &e : effect_catalog())
        if (e.type == type)
            return &e;
    return nullptr;
}

Effect make_effect(const std::string &type) {
    Effect e;
    e.type = type;
    if (const EffectInfo *info = effect_info(type))
        for (const auto &p : info->params)
            e.params[p.key] = p.def;
    return e;
}

double effect_value(const Effect &e, const std::string &key) {
    auto it = e.params.find(key);
    if (it != e.params.end())
        return it->second;
    if (const EffectInfo *info = effect_info(e.type))
        for (const auto &p : info->params)
            if (p.key == key)
                return p.def;
    return 0;
}

std::string video_filter(const Effect &e, double scale, int w, int h) {
    if (!e.enabled)
        return {};
    (void)w;
    (void)h;
    char buf[256];
    const auto v = [&](const char *k) { return effect_value(e, k); };
    if (e.type == "brightness") {
        const double b = v("brightness") / 200.0;  // eq: -1..1, but +-0.5 is plenty
        const double c = v("contrast");
        if (std::fabs(b) < 1e-4 && std::fabs(c - 1) < 1e-4)
            return {};
        std::snprintf(buf, sizeof buf, "eq=brightness=%.4f:contrast=%.4f", b, c);
        return buf;
    }
    if (e.type == "colour") {
        std::string f;
        const double s = v("saturation") / 100.0, hue = v("hue"), warm = v("warmth");
        if (std::fabs(s - 1) > 1e-4 || std::fabs(hue) > 1e-4) {
            std::snprintf(buf, sizeof buf, "hue=h=%.3f:s=%.4f", hue, s);
            f = buf;
        }
        if (std::fabs(warm) > 1e-4) {
            std::snprintf(buf, sizeof buf, "colortemperature=temperature=%.0f:mix=1", 6500.0 - warm * 30.0);
            f += (f.empty() ? "" : ",") + std::string(buf);
        }
        return f;
    }
    if (e.type == "blur") {
        const double sigma = v("amount") * scale / 2.0;
        if (sigma < 0.05)
            return {};
        std::snprintf(buf, sizeof buf, "gblur=sigma=%.3f", sigma);
        return buf;
    }
    if (e.type == "sharpen") {
        const double a = v("amount");
        if (a < 0.01)
            return {};
        std::snprintf(buf, sizeof buf, "unsharp=lx=5:ly=5:la=%.3f:cx=5:cy=5:ca=0", a);
        return buf;
    }
    if (e.type == "vignette") {
        const double s = v("strength") / 100.0;
        if (s < 0.005)
            return {};
        std::snprintf(buf, sizeof buf, "vignette=angle=%.4f", s * 1.2);
        return buf;
    }
    if (e.type == "bw") {
        const double a = v("amount") / 100.0;
        if (a < 0.005)
            return {};
        std::snprintf(buf, sizeof buf, "hue=s=%.4f", 1.0 - a);
        return buf;
    }
    if (e.type == "sepia") {
        const double a = v("amount") / 100.0;
        if (a < 0.005)
            return {};
        const double k = 1 - a;
        std::snprintf(buf, sizeof buf,
                      "colorchannelmixer=rr=%.4f:rg=%.4f:rb=%.4f:gr=%.4f:gg=%.4f:gb=%.4f:br=%.4f:bg=%.4f:bb=%.4f",
                      k + a * 0.393, a * 0.769, a * 0.189, a * 0.349, k + a * 0.686, a * 0.168, a * 0.272, a * 0.534,
                      k + a * 0.131);
        return buf;
    }
    return {};
}

CropBox clip_crop(const Clip &c) {
    CropBox b;
    if (const Effect *e = c.effect("crop")) {
        b.l = std::clamp(effect_value(*e, "left") / 100.0, 0.0, 0.45);
        b.r = std::clamp(effect_value(*e, "right") / 100.0, 0.0, 0.45);
        b.t = std::clamp(effect_value(*e, "top") / 100.0, 0.0, 0.45);
        b.b = std::clamp(effect_value(*e, "bottom") / 100.0, 0.0, 0.45);
    }
    return b;
}

std::string effects_key(const Clip &c) {
    std::string k;
    char buf[64];
    for (const auto &e : c.effects) {
        if (!e.enabled)
            continue;
        k += e.type;
        for (const auto &p : e.params) {
            std::snprintf(buf, sizeof buf, ":%s=%.5g", p.first.c_str(), p.second);
            k += buf;
        }
        k += ";";
    }
    return k;
}

double audio_fade_gain(const Clip &c, Micros t) {
    const Effect *f = c.effect("afade");
    if (!f)
        return 1.0;
    double g = 1.0;
    const double since = double(t) / kSecond;
    const double until = double(c.duration() - t) / kSecond;
    const double fin = effect_value(*f, "in"), fout = effect_value(*f, "out");
    if (fin > 0 && since < fin)
        g *= std::clamp(since / fin, 0.0, 1.0);
    if (fout > 0 && until < fout)
        g *= std::clamp(until / fout, 0.0, 1.0);
    return g;
}

double audio_gain_db(const Clip &c) {
    const Effect *f = c.effect("volume");
    return f ? effect_value(*f, "gain") : 0.0;
}

}  // namespace lve
