// SPDX-License-Identifier: GPL-3.0-or-later

#include "effects.hpp"

#include "av.hpp"
#include "media.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <vector>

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
        {"chroma", "Chroma Key", false,
         {{"r", "Red", 0, 255, 0, 1, "", 0},
          {"g", "Green", 0, 255, 255, 1, "", 0},
          {"b", "Blue", 0, 255, 0, 1, "", 0},
          {"similarity", "Similarity", 1, 100, 18, 1, "%", 0},
          {"blend", "Softness", 0, 100, 8, 1, "%", 0},
          {"spill", "Spill suppress", 0, 100, 40, 1, "%", 0}}},
        {"stabilize", "Stabilize", false, {{"strength", "Strength", 0, 100, 55, 1, "%", 0}}},
        {"vdenoise", "Denoise", false,
         {{"strength", "Strength", 0, 100, 35, 1, "%", 0}, {"temporal", "Temporal", 0, 100, 40, 1, "%", 0}}},
        {"crt", "Retro CRT", false,
         {{"scanlines", "Scanlines", 0, 100, 45, 1, "%", 0},
          {"curve", "Curvature", 0, 100, 28, 1, "%", 0},
          {"glow", "Glow", 0, 100, 22, 1, "%", 0}}},
        {"blurfill", "Blurred fill", false, {{"blur", "Blur", 0, 40, 18, 0.5, "px", 1}}},
        // Audio.
        {"volume", "Volume", true, {{"gain", "Gain", -24, 24, 0, 0.5, "dB", 1}}},
        {"afade", "Fade in / out", true,
         {{"in", "Fade in", 0, 10, 1, 0.1, "s", 1}, {"out", "Fade out", 0, 10, 1, 0.1, "s", 1}}},
        {"eq", "Equalizer", true,
         {{"bass", "Bass", -12, 12, 0, 0.5, "dB", 1},
          {"mid", "Mid", -12, 12, 0, 0.5, "dB", 1},
          {"treble", "Treble", -12, 12, 0, 0.5, "dB", 1}}},
        {"denoise", "Noise reduction", true, {{"amount", "Amount", 1, 40, 12, 1, "dB", 0}}},
        {"compress", "Compressor", true,
         {{"preset", "Preset", 0, 3, 1, 1, "", 0},
          {"threshold", "Threshold", -40, 0, -18, 0.5, "dB", 1},
          {"ratio", "Ratio", 1, 20, 3, 0.1, "", 1},
          {"makeup", "Makeup", 0, 18, 3, 0.5, "dB", 1},
          {"limit", "Limiter", 0, 1, 1, 1, "", 0}}},
        {"duck", "Duck under voice", true,
         {{"amount", "Amount", 0, 36, 12, 0.5, "dB", 1},
          {"attack", "Attack", 0.005, 0.4, 0.04, 0.005, "s", 3},
          {"release", "Release", 0.05, 1.5, 0.28, 0.01, "s", 2}}},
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

bool filter_available(const char *name) { return name && avfilter_get_by_name(name) != nullptr; }

bool clip_chroma(const Clip &c) {
    const Effect *e = c.effect("chroma");
    return e && e->enabled;
}

bool clip_blurfill(const Clip &c) {
    const Effect *e = c.effect("blurfill");
    return e && e->enabled;
}

double clip_blurfill_sigma(const Clip &c, double scale) {
    const Effect *e = c.effect("blurfill");
    if (!e || !e->enabled)
        return 0;
    return std::max(0.0, effect_value(*e, "blur") * scale / 2.0);
}

namespace {

std::string escape_filter_path(const std::string &p) {
    std::string o;
    for (char c : p) {
        if (c == '\\' || c == ':' || c == '\'' || c == '[' || c == ']' || c == ',')
            o += '\\';
        o += c;
    }
    return o;
}

std::string stab_cache_path(const std::string &media) {
    gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, media.c_str(), -1);
    struct stat st {};
    long long mtime = 0, size = 0;
    if (stat(media.c_str(), &st) == 0) {
        mtime = (long long)st.st_mtime;
        size = (long long)st.st_size;
    }
    const char *base = g_get_user_cache_dir();
    gchar *dir = g_build_filename(base ? base : "/tmp", "lunduke-video-editor", "stab", nullptr);
    g_mkdir_with_parents(dir, 0755);
    gchar *file = g_strdup_printf("%s/%s-%lld-%lld.trf", dir, sum ? sum : "x", mtime, size);
    std::string out_path = file;
    g_free(file);
    g_free(dir);
    g_free(sum);
    return out_path;
}

// First pass of vidstab: write a transforms file for the whole media file.
// PTS follow source time (1/30 s) so a trimmed clip can look up the same
// transform as the untrimmed clip at that source time.
bool write_vidstab(const std::string &media, const std::string &trf) {
    if (g_file_test(trf.c_str(), G_FILE_TEST_EXISTS))
        return true;
    if (!filter_available("vidstabdetect"))
        return false;
    try {
        VideoSource src(media);
        AVFilterGraph *g = avfilter_graph_alloc();
        char buf[768];
        std::snprintf(buf, sizeof buf,
                      "buffer@in=video_size=%dx%d:pix_fmt=%d:time_base=1/30:pixel_aspect=1/1,"
                      "vidstabdetect=result=%s:shakiness=6:accuracy=8,buffersink@out",
                      src.width(), src.height(), int(src.pix_fmt()), escape_filter_path(trf).c_str());
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(g, buf, &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        if (ret >= 0)
            ret = avfilter_graph_config(g, nullptr);
        if (ret < 0) {
            avfilter_graph_free(&g);
            return false;
        }
        AVFilterContext *in = avfilter_graph_get_filter(g, "buffer@in");
        AVFilterContext *out = avfilter_graph_get_filter(g, "buffersink@out");
        const Micros dur = std::max<Micros>(src.duration(), kSecond / 10);
        const Micros step = kSecond / 15;
        FramePtr got = make_frame();
        for (Micros t = 0; t < dur; t += step) {
            const AVFrame *f = src.frame_at(t);
            if (!f)
                break;
            FramePtr copy = ref_frame(f);
            copy->pts = av_rescale(t, 30, kSecond);
            if (av_buffersrc_add_frame_flags(in, copy.get(), 0) < 0)
                break;
            while (av_buffersink_get_frame(out, got.get()) >= 0)
                av_frame_unref(got.get());
        }
        if (av_buffersrc_add_frame_flags(in, nullptr, 0) < 0) {
            avfilter_graph_free(&g);
            return g_file_test(trf.c_str(), G_FILE_TEST_EXISTS);
        }
        while (av_buffersink_get_frame(out, got.get()) >= 0)
            av_frame_unref(got.get());
        avfilter_graph_free(&g);
        return g_file_test(trf.c_str(), G_FILE_TEST_EXISTS);
    } catch (...) {
        return false;
    }
}

std::string stabilize_filter(const Effect &e, const Clip *clip) {
    const double s = std::clamp(effect_value(e, "strength") / 100.0, 0.0, 1.0);
    if (s < 0.01)
        return {};
    if (clip && !clip->path.empty() && filter_available("vidstabtransform") && filter_available("vidstabdetect")) {
        static std::mutex mu;
        static std::map<std::string, std::string> ready;
        std::string trf;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = ready.find(clip->path);
            if (it != ready.end())
                trf = it->second;
        }
        if (trf.empty()) {
            trf = stab_cache_path(clip->path);
            if (write_vidstab(clip->path, trf)) {
                std::lock_guard<std::mutex> lk(mu);
                ready[clip->path] = trf;
            } else {
                trf.clear();
            }
        }
        if (!trf.empty()) {
            char buf[512];
            const int smooth = std::max(4, int(std::lround(8 + s * 24)));
            std::snprintf(buf, sizeof buf, "vidstabtransform=input=%s:smoothing=%d:optzoom=1:interpol=linear",
                          escape_filter_path(trf).c_str(), smooth);
            return buf;
        }
    }
    if (filter_available("deshake")) {
        char buf[160];
        const int rx = std::max(8, int(std::lround(8 + s * 24)));
        std::snprintf(buf, sizeof buf, "deshake=rx=%d:ry=%d:edge=mirror:blocksize=8", rx, rx);
        return buf;
    }
    return {};
}

}  // namespace

std::string video_filter(const Effect &e, double scale, int w, int h, const Clip *clip, bool preview) {
    if (!e.enabled)
        return {};
    (void)w;
    (void)h;
    char buf[768];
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
    if (e.type == "chroma") {
        const int r = std::clamp(int(std::lround(v("r"))), 0, 255);
        const int g = std::clamp(int(std::lround(v("g"))), 0, 255);
        const int b = std::clamp(int(std::lround(v("b"))), 0, 255);
        const double sim = std::clamp(v("similarity") / 100.0, 0.01, 1.0);
        const double blend = std::clamp(v("blend") / 100.0, 0.0, 1.0);
        std::string f;
        if (filter_available("chromakey")) {
            std::snprintf(buf, sizeof buf, "chromakey=color=0x%02x%02x%02x:similarity=%.4f:blend=%.4f", r, g, b, sim,
                          blend);
            f = buf;
        } else if (filter_available("colorkey")) {
            std::snprintf(buf, sizeof buf, "colorkey=color=0x%02x%02x%02x:similarity=%.4f:blend=%.4f", r, g, b, sim, blend);
            f = buf;
        }
        const double spill = std::clamp(v("spill") / 100.0, 0.0, 1.0);
        if (spill > 0.01 && filter_available("despill")) {
            const char *type = (g >= r && g >= b) ? "green" : (b >= r && b >= g) ? "blue" : "green";
            std::snprintf(buf, sizeof buf, "despill=type=%s:mix=%.3f:expand=0.1", type, spill);
            f += (f.empty() ? "" : ",") + std::string(buf);
        }
        if (!f.empty())
            f += ",format=yuva420p";
        return f;
    }
    if (e.type == "stabilize")
        return stabilize_filter(e, clip);
    if (e.type == "vdenoise") {
        const double s = std::clamp(v("strength") / 100.0, 0.0, 1.0);
        const double t = std::clamp(v("temporal") / 100.0, 0.0, 1.0);
        if (s < 0.01 && t < 0.01)
            return {};
        if (filter_available("hqdn3d")) {
            // Preview: one-frame spatial denoise (temporal taps off). Export keeps hqdn3d.
            if (preview)
                std::snprintf(buf, sizeof buf, "hqdn3d=%.2f:%.2f:%.2f:%.2f", 1.5 + s * 6.0, 1.2 + s * 4.5, 0.0, 0.0);
            else
                std::snprintf(buf, sizeof buf, "hqdn3d=%.2f:%.2f:%.2f:%.2f", 1.5 + s * 6.0, 1.2 + s * 4.5, 2.0 + t * 8.0,
                              1.5 + t * 6.0);
            return buf;
        }
        if (filter_available("nlmeans")) {
            std::snprintf(buf, sizeof buf, "nlmeans=s=%.2f:p=5:r=9", 1.0 + s * 6.0);
            return buf;
        }
        return {};
    }
    if (e.type == "crt") {
        const double scan = std::clamp(v("scanlines") / 100.0, 0.0, 1.0);
        const double curve = std::clamp(v("curve") / 100.0, 0.0, 1.0);
        const double glow = std::clamp(v("glow") / 100.0, 0.0, 1.0);
        if (scan < 0.01 && curve < 0.01 && glow < 0.01)
            return {};
        std::string f;
        if (scan > 0.01) {
            const double k = 0.18 + scan * 0.42;
            std::snprintf(buf, sizeof buf, "geq=lum='lum(X,Y)*(1-%.3f*mod(Y,2))':cb='cb(X,Y)':cr='cr(X,Y)'", k);
            f = buf;
        }
        if (curve > 0.01 && filter_available("lenscorrection")) {
            std::snprintf(buf, sizeof buf, "lenscorrection=cx=0.5:cy=0.5:k1=%.4f:k2=%.4f", -0.04 - curve * 0.18,
                          -curve * 0.04);
            f += (f.empty() ? "" : ",") + std::string(buf);
        }
        if (glow > 0.01) {
            std::snprintf(buf, sizeof buf, "vignette=angle=%.4f:mode=forward", 0.25 + glow * 0.55);
            f += (f.empty() ? "" : ",") + std::string(buf);
            std::snprintf(buf, sizeof buf, "eq=contrast=%.3f:saturation=%.3f:gamma=%.3f", 1.0 + glow * 0.12,
                          1.0 + glow * 0.08, 1.0 + glow * 0.04);
            f += (f.empty() ? "" : ",") + std::string(buf);
        }
        return f;
    }
    // blurfill is placement, handled by the compositor.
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

double clip_audio_peak(const Clip &c) {
    if (c.path.empty() || is_sequence_path(c.path))
        return 0;
    try {
        AudioSource src(c.path);
        const Micros dur = std::max<Micros>(c.duration(), kSecond / 50);
        const int block = 1024;
        std::vector<float> buf(std::size_t(block) * 2);
        double peak = 0;
        for (Micros t = 0; t < dur; t += Micros(block) * kSecond / AudioSource::kRate) {
            src.read(c.source_time(c.start + t), block, buf.data());
            for (float s : buf)
                peak = std::max(peak, double(std::fabs(s)));
        }
        return peak;
    } catch (...) {
        return 0;
    }
}

double normalize_gain_for_peak(double peak) {
    if (peak < 1e-6)
        return 1.0;
    const double target = 0.891250938;  // -1 dBFS
    return std::clamp(target / peak, 0.0, Project::kMaxClipVolume);
}

}  // namespace lve
