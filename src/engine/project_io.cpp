// SPDX-License-Identifier: GPL-3.0-or-later

#include "project_io.hpp"

#include <glib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>

namespace lve {

namespace {

std::string esc(const std::string &s) {
    gchar *e = g_markup_escape_text(s.c_str(), -1);
    std::string out = e;
    g_free(e);
    return out;
}

std::string num(double v) {
    char buf[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(buf, sizeof buf, "%.6g", v);
    return buf;
}

std::string hex(std::uint32_t c) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "#%08x", c);
    return buf;
}

const char *kind_name(TrackKind k) {
    switch (k) {
    case TrackKind::Video:
        return "video";
    case TrackKind::Overlay:
        return "overlay";
    case TrackKind::Audio:
        return "audio";
    }
    return "video";
}

const char *clip_kind_name(ClipKind k) {
    switch (k) {
    case ClipKind::Media:
        return "media";
    case ClipKind::Image:
        return "image";
    case ClipKind::Text:
        return "text";
    case ClipKind::Adjust:
        return "adjust";
    }
    return "media";
}

const char *media_type_name(MediaType t) {
    switch (t) {
    case MediaType::Video:
        return "video";
    case MediaType::Audio:
        return "audio";
    case MediaType::Image:
        return "image";
    }
    return "video";
}

std::string attr(const char *name, const std::string &value) { return std::string(" ") + name + "=\"" + esc(value) + "\""; }
std::string attr(const char *name, double value) { return std::string(" ") + name + "=\"" + num(value) + "\""; }
std::string attr_i(const char *name, long long value) {
    return std::string(" ") + name + "=\"" + std::to_string(value) + "\"";
}

bool exists(const std::string &p) { return !p.empty() && g_file_test(p.c_str(), G_FILE_TEST_EXISTS); }

}  // namespace

std::string dir_of(const std::string &path) {
    gchar *d = g_path_get_dirname(path.c_str());
    std::string out = d;
    g_free(d);
    if (!g_path_is_absolute(out.c_str())) {
        gchar *cwd = g_get_current_dir();
        gchar *abs = g_build_filename(cwd, out.c_str(), nullptr);
        out = abs;
        g_free(abs);
        g_free(cwd);
    }
    return out;
}

std::string relative_path(const std::string &path, const std::string &base_dir) {
    if (path.empty() || base_dir.empty() || path[0] != '/' || base_dir[0] != '/')
        return path;
    auto split = [](const std::string &p) {
        std::vector<std::string> parts;
        std::size_t i = 0;
        while (i < p.size()) {
            std::size_t j = p.find('/', i);
            if (j == std::string::npos)
                j = p.size();
            if (j > i)
                parts.push_back(p.substr(i, j - i));
            i = j + 1;
        }
        return parts;
    };
    const auto a = split(path), b = split(base_dir);
    std::size_t common = 0;
    while (common < a.size() && common < b.size() && a[common] == b[common])
        ++common;
    if (common == 0)
        return path;  // nothing shared but the root: keep it absolute
    std::string out;
    for (std::size_t i = common; i < b.size(); ++i)
        out += "../";
    for (std::size_t i = common; i < a.size(); ++i) {
        out += a[i];
        if (i + 1 < a.size())
            out += "/";
    }
    return out.empty() ? "." : out;
}

int fold_volume_effects(Project &p) {
    int n = 0;
    auto fold_tracks = [&](std::vector<Track> &tracks) {
        for (auto &t : tracks)
            for (auto &c : t.clips) {
                auto it = std::find_if(c.effects.begin(), c.effects.end(), [](const Effect &e) { return e.type == "volume"; });
                if (it == c.effects.end())
                    continue;
                if (it->enabled) {
                    const auto g = it->params.find("gain");
                    const double db = g != it->params.end() && std::isfinite(g->second) ? g->second : 0.0;
                    const double f = std::pow(10.0, std::clamp(db, -60.0, 24.0) / 20.0);
                    c.volume = std::clamp(c.volume * f, 0.0, Project::kMaxClipVolume);
                    for (auto &kv : c.keys)
                        if (kv.first == "volume")
                            for (Key &k : kv.second)
                                k.v = std::clamp(k.v * f, 0.0, Project::kMaxClipVolume);
                }
                c.effects.erase(it);
                ++n;
            }
    };
    fold_tracks(p.tracks);
    for (Sequence &s : p.sequences)
        fold_tracks(s.tracks);
    return n;
}

int project_format_needed(const Project &p) {
    for (const auto &t : p.tracks)
        for (const auto &c : t.clips)
            if (c.kind == ClipKind::Text &&
                (int(c.text.anim_in) >= 3 || int(c.text.anim_out) >= 3))
                return 5;
    if (!p.folders.empty())
        return 4;
    for (const auto &m : p.media)
        if (m.folder || m.label || m.favorite)
            return 4;
    for (const auto &t : p.tracks) {
        if (t.voice || t.duck)
            return 4;
        for (const auto &c : t.clips)
            if (c.pan != 0.0)
                return 4;
    }
    if (!p.sequences.empty() || p.sequence_id != 1 || p.sequence_name != "Sequence 1")
        return 3;  // FW8
    if (p.precision != 8 || !p.output_lut.empty())
        return 3;
    for (const auto &t : p.tracks)
        if (!t.lut.empty())
            return 3;
    for (const auto &t : p.tracks)
        for (const auto &c : t.clips)
            if (c.kind == ClipKind::Adjust || c.grade != Grade())
                return 3;
    for (const auto &t : p.tracks)
        for (const auto &c : t.clips)
            if (c.interp.any())
                return 3;
    for (const auto &t : p.tracks)
        if (t.captions)
            return 2;
    for (const auto &t : p.tracks)
        for (const auto &c : t.clips)
            if (c.speed != 1.0 || c.hold > 0 || !c.keys.empty())
                return 2;
    return 1;
}

std::string project_to_xml(const Project &p, const std::string &base) {
    std::string x = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    x += "<lve" + attr_i("version", project_format_needed(p)) + attr_i("width", p.width) + attr_i("height", p.height) +
         attr("fps", std::to_string(p.fps_num) + "/" + std::to_string(p.fps_den)) + attr_i("rate", p.sample_rate) +
         attr_i("next-id", p.next_id()) + attr_i("in", p.in_point) + attr_i("out", p.out_point) +
         (p.precision != 8 ? attr_i("precision", p.precision) : std::string()) +
         (p.sequences.empty() && p.sequence_id == 1 && p.sequence_name == "Sequence 1"
              ? std::string()
              : attr_i("sequence-id", p.sequence_id) + attr("sequence-name", p.sequence_name)) +
         (!p.output_lut.empty() ? attr("output-lut", p.output_lut) + attr("output-lut-rel", relative_path(p.output_lut, base))
                                : std::string()) +
         ">\n";
    for (const auto &m : p.media) {
        // Pending probes are saved as a path so Save / autosave cannot drop
        // a file the user already imported. Load re-probes them.
        x += "  <media" + attr("path", m.path) + attr("rel", relative_path(m.path, base)) + attr("name", m.name) +
             attr("type", std::string(media_type_name(m.type))) + attr_i("duration", m.duration) +
             attr_i("width", m.width) + attr_i("height", m.height) + attr_i("audio", m.has_audio) +
             attr_i("video", m.has_video) + attr("fps", m.fps) + attr("codecs", m.codecs) +
             (m.folder ? attr_i("folder", m.folder) : std::string()) +
             (m.label ? attr_i("label", m.label) : std::string()) + (m.favorite ? attr_i("favorite", 1) : std::string()) +
             (m.added ? attr_i("added", m.added) : std::string()) +
             (m.pending ? attr_i("pending", 1) : std::string()) + "/>\n";
    }
    for (const auto &f : p.folders)
        x += "  <folder" + attr_i("id", f.id) + attr("name", f.name) +
             (f.parent ? attr_i("parent", f.parent) : std::string()) + "/>\n";
    auto write_tracks = [&](const std::vector<Marker> &markers, const std::vector<Track> &tracks) {
    for (const auto &m : markers)
        x += "  <marker" + attr_i("t", m.time) + attr("name", m.name) + "/>\n";
    for (const auto &t : tracks) {
        x += "  <track" + attr_i("id", t.id) + attr("kind", std::string(kind_name(t.kind))) + attr("name", t.name) +
             attr("volume", t.volume) + attr_i("muted", t.muted) + attr_i("solo", t.solo) + attr_i("locked", t.locked) +
             attr_i("hidden", t.hidden) + (t.captions ? attr_i("captions", 1) + attr_i("caption-place", t.caption_place) : std::string()) +
             (t.lut.empty() ? std::string() : attr("lut", t.lut) + attr("lut-rel", relative_path(t.lut, base))) +
             (t.voice ? attr_i("voice", 1) : std::string()) + (t.duck ? attr_i("duck", 1) : std::string()) +
             (t.duck ? attr("duck-amount", t.duck_amount) + attr("duck-attack", t.duck_attack) +
                           attr("duck-release", t.duck_release)
                     : std::string()) +
             ">\n";
        if (t.captions) {
            const TextStyle &s = t.caption_style;
            x += "    <caption-style" + attr("font", s.font) + attr("size", s.size) + attr_i("bold", s.bold) +
                 attr_i("italic", s.italic) + attr("color", hex(s.color)) + attr("outline", hex(s.outline)) +
                 attr("outline-width", s.outline_width) + attr_i("shadow", s.shadow) + attr_i("box", s.box) +
                 attr("box-color", hex(s.box_color)) + attr_i("padding", s.padding) + "/>\n";
        }
        for (const auto &c : t.clips) {
            x += "    <clip" + attr_i("id", c.id) + attr("kind", std::string(clip_kind_name(c.kind))) +
                 attr("name", c.name);
            if (is_sequence_path(c.path))
                x += attr("path", c.path);
            else if (!c.path.empty())
                x += attr("path", c.path) + attr("rel", relative_path(c.path, base));
            x += attr_i("in", c.in) + attr_i("out", c.out) + attr_i("start", c.start) +
                 attr_i("length", c.source_length) + attr_i("link", c.link) + attr_i("pair", c.pair) +
                 attr_i("fit", c.fit) + (c.fill ? attr_i("fill", 1) : std::string()) + attr("x", c.xf.x) + attr("y", c.xf.y) + attr("scale", c.xf.scale) +
                 attr("opacity", c.xf.opacity) + attr("rotation", c.xf.rotation) + attr("volume", c.volume) +
                 (c.pan != 0.0 ? attr("pan", c.pan) : std::string()) +
                 attr_i("transition", c.transition) + (c.speed != 1.0 ? attr("speed", c.speed) : std::string()) +
                 (c.hold > 0 ? attr_i("hold", c.hold) : std::string()) +
                 (c.transition_type != TransitionType::Crossfade
                      ? attr("transition-type", std::string(transition_key(c.transition_type)))
                      : std::string()) +
                 ">\n";
            if (c.kind == ClipKind::Text) {
                const TextStyle &s = c.text;
                x += "      <text" + attr("font", s.font) + attr("size", s.size) + attr_i("bold", s.bold) +
                     attr_i("italic", s.italic) + attr_i("align", s.align) + attr("color", hex(s.color)) +
                     attr("outline", hex(s.outline)) + attr("outline-width", s.outline_width) +
                     attr_i("shadow", s.shadow) + attr_i("box", s.box) + attr("box-color", hex(s.box_color)) +
                     attr("accent", hex(s.accent)) + attr_i("padding", s.padding) +
                     attr_i("anim-in", int(s.anim_in)) + attr_i("anim-out", int(s.anim_out)) +
                     (s.wrap > 0 ? attr_i("wrap", s.wrap) : std::string()) + ">" + esc(s.text) +
                     "</text>\n";
            }
            const Grade &gd = c.grade;
            if (gd != Grade()) {
                auto four = [](const double *v) {
                    return num(v[0]) + " " + num(v[1]) + " " + num(v[2]) + " " + num(v[3]);
                };
                x += "      <grade" + attr_i("enabled", gd.enabled) +
                     (gd.lut.empty() ? std::string() : attr("lut", gd.lut) + attr("lut-rel", relative_path(gd.lut, base))) +
                     attr("lut-mix", gd.lut_mix) + attr("lift", four(gd.lift)) + attr("gamma", four(gd.gamma)) +
                     attr("gain", four(gd.gain)) + attr("temperature", gd.temperature) + attr("tint", gd.tint) +
                     attr("contrast", gd.contrast) + attr("pivot", gd.pivot) + attr("saturation", gd.saturation) + ">";
                for (int ch = 0; ch < 4; ++ch) {
                    if (gd.curves[ch].empty())
                        continue;
                    std::string pts;
                    for (const auto &pt : gd.curves[ch])
                        pts += (pts.empty() ? "" : " ") + num(pt.first) + "," + num(pt.second);
                    x += "<curve" + attr_i("ch", ch) + attr("pts", pts) + "/>";
                }
                x += "</grade>\n";
            }
            if (c.interp.any())
                x += "      <interpret" + attr_i("space", c.interp.space) + attr_i("range", c.interp.range) +
                     attr("fps", c.interp.fps) + attr_i("field", c.interp.field) +
                     (c.interp.motion ? attr_i("motion", c.interp.motion) : std::string()) + "/>\n";
            for (const auto &kv : c.keys)
                for (const Key &k : kv.second)
                    x += "      <key" + attr("p", kv.first) + attr_i("t", k.t) + attr("v", k.v) + "/>\n";
            for (const auto &e : c.effects) {
                x += "      <effect" + attr("type", e.type) + attr_i("enabled", e.enabled) + ">";
                for (const auto &kv : e.params)
                    x += "<param" + attr("name", kv.first) + attr("value", kv.second) + "/>";
                x += "</effect>\n";
            }
            x += "    </clip>\n";
        }
        x += "  </track>\n";
    }
    };
    write_tracks(p.markers, p.tracks);
    // FW8: the other sequences.
    for (const Sequence &sq : p.sequences) {
        x += "  <sequence" + attr_i("id", sq.id) + attr("name", sq.name) + attr_i("in", sq.in_point) +
             attr_i("out", sq.out_point) + ">\n";
        write_tracks(sq.markers, sq.tracks);
        x += "  </sequence>\n";
    }
    x += "</lve>\n";
    return x;
}

namespace {

struct ParseState {
    Project *project = nullptr;
    std::string base;
    std::vector<std::string> *missing = nullptr;
    std::set<std::string> missing_set;
    Track *track = nullptr;
    Clip *clip = nullptr;
    int sequence = -1;  // FW8: index in project->sequences while inside <sequence>
    Effect *effect = nullptr;
    bool in_text = false;
    bool in_grade = false;
    bool seen_root = false;
    int max_id = 0;
};

const char *get(const gchar **names, const gchar **values, const char *key) {
    for (int i = 0; names[i]; ++i)
        if (std::strcmp(names[i], key) == 0)
            return values[i];
    return nullptr;
}

long long get_i(const gchar **n, const gchar **v, const char *key, long long def) {
    const char *s = get(n, v, key);
    return s ? g_ascii_strtoll(s, nullptr, 10) : def;
}

double get_d(const gchar **n, const gchar **v, const char *key, double def) {
    const char *s = get(n, v, key);
    return s ? g_ascii_strtod(s, nullptr) : def;
}

// V clamped to [LO, HI]; DEF if it is not a number.
double finite_clamp(double v, double lo, double hi, double def) {
    if (!std::isfinite(v))
        return std::clamp(def, lo, hi);
    return std::clamp(v, lo, hi);
}

std::string get_s(const gchar **n, const gchar **v, const char *key, const std::string &def = {}) {
    const char *s = get(n, v, key);
    return s ? std::string(s) : def;
}

std::uint32_t get_color(const gchar **n, const gchar **v, const char *key, std::uint32_t def) {
    const char *s = get(n, v, key);
    if (!s || s[0] != '#')
        return def;
    return std::uint32_t(g_ascii_strtoull(s + 1, nullptr, 16));
}

std::string resolve(ParseState &st, const std::string &abs, const std::string &rel) {
    if (exists(abs))
        return abs;
    if (!rel.empty()) {
        gchar *p = g_path_is_absolute(rel.c_str()) ? g_strdup(rel.c_str())
                                                   : g_build_filename(st.base.c_str(), rel.c_str(), nullptr);
        gchar *canon = g_canonicalize_filename(p, nullptr);
        std::string out = canon;
        g_free(canon);
        g_free(p);
        if (exists(out))
            return out;
    }
    const std::string shown = abs.empty() ? rel : abs;
    if (st.missing && st.missing_set.insert(shown).second)
        st.missing->push_back(shown);
    return shown;
}

void on_start(GMarkupParseContext *, const gchar *el, const gchar **n, const gchar **v, gpointer data, GError **err) {
    auto &st = *static_cast<ParseState *>(data);
    Project &p = *st.project;
    if (std::strcmp(el, "lve") == 0) {
        st.seen_root = true;
        const long long version = get_i(n, v, "version", 1);
        if (version > kProjectFormat) {
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                        "This project was made by a newer version of Lunduke Video Editor (format %lld).", version);
            return;
        }
        p.width = int(get_i(n, v, "width", 1920));
        p.height = int(get_i(n, v, "height", 1080));
        const std::string fps = get_s(n, v, "fps", "30/1");
        int num = 30, den = 1;
        if (std::sscanf(fps.c_str(), "%d/%d", &num, &den) < 1 || num <= 0)
            num = 30;
        if (den <= 0)
            den = 1;
        p.fps_num = num;
        p.fps_den = den;
        p.sample_rate = int(get_i(n, v, "rate", 48000));
        p.precision = get_i(n, v, "precision", 8) > 8 ? 10 : 8;
        if (get(n, v, "output-lut") || get(n, v, "output-lut-rel"))
            p.output_lut = resolve(st, get_s(n, v, "output-lut"), get_s(n, v, "output-lut-rel"));
        p.set_next_id(int(get_i(n, v, "next-id", 1)));
        p.in_point = get_i(n, v, "in", -1);
        p.out_point = get_i(n, v, "out", -1);
        p.sequence_id = int(std::max<long long>(1, get_i(n, v, "sequence-id", 1)));
        p.sequence_name = get_s(n, v, "sequence-name", "Sequence 1");
        if (p.width < 16 || p.height < 16 || p.width > 8192 || p.height > 8192) {
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "bad project size %dx%d", p.width,
                        p.height);
        }
        return;
    }
    if (!st.seen_root) {
        g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "not a Lunduke Video Editor project");
        return;
    }
    if (std::strcmp(el, "media") == 0) {
        MediaItem m;
        m.path = resolve(st, get_s(n, v, "path"), get_s(n, v, "rel"));
        m.name = get_s(n, v, "name");
        const std::string type = get_s(n, v, "type", "video");
        m.type = type == "audio" ? MediaType::Audio : type == "image" ? MediaType::Image : MediaType::Video;
        m.duration = get_i(n, v, "duration", 0);
        m.width = int(get_i(n, v, "width", 0));
        m.height = int(get_i(n, v, "height", 0));
        m.has_audio = get_i(n, v, "audio", 0) != 0;
        m.has_video = get_i(n, v, "video", 0) != 0;
        m.fps = get_d(n, v, "fps", 0);
        m.codecs = get_s(n, v, "codecs");
        m.folder = int(get_i(n, v, "folder", 0));
        m.label = int(std::clamp<long long>(get_i(n, v, "label", 0), 0, 7));
        m.favorite = get_i(n, v, "favorite", 0) != 0;
        m.added = get_i(n, v, "added", 0);
        m.pending = get_i(n, v, "pending", 0) != 0;
        p.media.push_back(m);
    } else if (std::strcmp(el, "folder") == 0) {
        MediaFolder f;
        f.id = int(get_i(n, v, "id", 0));
        f.name = get_s(n, v, "name", "Folder");
        f.parent = int(get_i(n, v, "parent", 0));
        if (f.id > 0)
            p.folders.push_back(f);
        st.max_id = std::max(st.max_id, f.id);
    } else if (std::strcmp(el, "sequence") == 0) {
        Sequence sq;
        sq.id = int(get_i(n, v, "id", 0));
        sq.name = get_s(n, v, "name", "Sequence");
        sq.in_point = get_i(n, v, "in", -1);
        sq.out_point = get_i(n, v, "out", -1);
        p.sequences.push_back(sq);
        st.sequence = int(p.sequences.size()) - 1;
    } else if (std::strcmp(el, "marker") == 0) {
        (st.sequence >= 0 ? p.sequences[std::size_t(st.sequence)].markers : p.markers)
            .push_back({get_i(n, v, "t", 0), get_s(n, v, "name")});
    } else if (std::strcmp(el, "track") == 0) {
        Track t;
        t.id = int(get_i(n, v, "id", 0));
        const std::string kind = get_s(n, v, "kind", "video");
        t.kind = kind == "audio" ? TrackKind::Audio : kind == "overlay" ? TrackKind::Overlay : TrackKind::Video;
        t.name = get_s(n, v, "name");
        t.volume = get_d(n, v, "volume", 1.0);
        t.muted = get_i(n, v, "muted", 0) != 0;
        t.solo = get_i(n, v, "solo", 0) != 0;
        t.locked = get_i(n, v, "locked", 0) != 0;
        t.hidden = get_i(n, v, "hidden", 0) != 0;
        t.voice = t.kind == TrackKind::Audio && get_i(n, v, "voice", 0) != 0;
        t.duck = t.kind == TrackKind::Audio && get_i(n, v, "duck", 0) != 0;
        t.duck_amount = get_d(n, v, "duck-amount", 12);
        t.duck_attack = get_d(n, v, "duck-attack", 0.04);
        t.duck_release = get_d(n, v, "duck-release", 0.28);
        t.captions = t.kind == TrackKind::Overlay && get_i(n, v, "captions", 0) != 0;
        t.caption_place = int(std::clamp<long long>(get_i(n, v, "caption-place", 0), 0, 1));
        if (get(n, v, "lut") || get(n, v, "lut-rel"))
            t.lut = resolve(st, get_s(n, v, "lut"), get_s(n, v, "lut-rel"));
        st.max_id = std::max(st.max_id, t.id);
        auto &dest = st.sequence >= 0 ? p.sequences[std::size_t(st.sequence)].tracks : p.tracks;
        dest.push_back(t);
        st.track = &dest.back();
    } else if (std::strcmp(el, "clip") == 0) {
        if (!st.track) {
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "clip outside a track");
            return;
        }
        Clip c;
        c.id = int(get_i(n, v, "id", 0));
        const std::string kind = get_s(n, v, "kind", "media");
        c.kind = kind == "text"     ? ClipKind::Text
                 : kind == "image"  ? ClipKind::Image
                 : kind == "adjust" ? ClipKind::Adjust
                                    : ClipKind::Media;
        c.name = get_s(n, v, "name");
        if (is_sequence_path(get_s(n, v, "path")))
            c.path = get_s(n, v, "path");  // FW8: a nested sequence
        else if (get(n, v, "path") || get(n, v, "rel"))
            c.path = resolve(st, get_s(n, v, "path"), get_s(n, v, "rel"));
        c.in = get_i(n, v, "in", 0);
        c.out = get_i(n, v, "out", 0);
        c.start = get_i(n, v, "start", 0);
        c.source_length = get_i(n, v, "length", 0);
        c.link = int(get_i(n, v, "link", 0));
        c.pair = int(get_i(n, v, "pair", 0));
        c.fit = get_i(n, v, "fit", 1) != 0;
        c.fill = get_i(n, v, "fill", 0) != 0;
        c.xf.x = get_d(n, v, "x", 0);
        c.xf.y = get_d(n, v, "y", 0);
        c.xf.scale = get_d(n, v, "scale", 1);
        c.xf.opacity = get_d(n, v, "opacity", 1);
        c.xf.rotation = get_d(n, v, "rotation", 0);
        c.volume = get_d(n, v, "volume", 1);
        c.pan = std::clamp(get_d(n, v, "pan", 0), -1.0, 1.0);
        c.transition = get_i(n, v, "transition", 0);
        c.speed = finite_clamp(get_d(n, v, "speed", 1.0), Project::kMinSpeed, Project::kMaxSpeed, 1.0);
        c.hold = std::max<long long>(0, get_i(n, v, "hold", 0));
        // Unknown types (a newer file) fall back to a crossfade.
        if (!transition_from_key(get_s(n, v, "transition-type", "crossfade"), c.transition_type))
            c.transition_type = TransitionType::Crossfade;
        st.max_id = std::max(st.max_id, c.id);
        st.track->clips.push_back(c);
        st.clip = &st.track->clips.back();
    } else if (std::strcmp(el, "caption-style") == 0 && st.track && !st.clip) {
        TextStyle &s = st.track->caption_style;
        s.font = get_s(n, v, "font", s.font);
        s.size = std::clamp(get_d(n, v, "size", s.size), 6.0, 400.0);
        s.bold = get_i(n, v, "bold", s.bold) != 0;
        s.italic = get_i(n, v, "italic", s.italic) != 0;
        s.color = get_color(n, v, "color", s.color);
        s.outline = get_color(n, v, "outline", s.outline);
        s.outline_width = std::clamp(get_d(n, v, "outline-width", s.outline_width), 0.0, 40.0);
        s.shadow = get_i(n, v, "shadow", s.shadow) != 0;
        s.box = get_i(n, v, "box", s.box) != 0;
        s.box_color = get_color(n, v, "box-color", s.box_color);
        s.padding = int(std::clamp<long long>(get_i(n, v, "padding", s.padding), 0, 200));
    } else if (std::strcmp(el, "text") == 0 && st.clip) {
        TextStyle &s = st.clip->text;
        s.font = get_s(n, v, "font", s.font);
        // Bounded like the caption style: a huge size made pango fail and
        // the export leak (review-1 B6).
        s.size = finite_clamp(get_d(n, v, "size", s.size), 4.0, 1000.0, s.size);
        s.bold = get_i(n, v, "bold", s.bold) != 0;
        s.italic = get_i(n, v, "italic", s.italic) != 0;
        s.align = int(get_i(n, v, "align", s.align));
        s.color = get_color(n, v, "color", s.color);
        s.outline = get_color(n, v, "outline", s.outline);
        s.outline_width = finite_clamp(get_d(n, v, "outline-width", s.outline_width), 0.0, 40.0, s.outline_width);
        s.shadow = get_i(n, v, "shadow", s.shadow) != 0;
        s.box = get_i(n, v, "box", s.box) != 0;
        s.box_color = get_color(n, v, "box-color", s.box_color);
        s.accent = get_color(n, v, "accent", s.accent);
        s.padding = int(std::clamp<long long>(get_i(n, v, "padding", s.padding), 0, 200));
        s.anim_in = TextAnim(std::clamp<long long>(get_i(n, v, "anim-in", 1), 0, 4));
        s.anim_out = TextAnim(std::clamp<long long>(get_i(n, v, "anim-out", 1), 0, 4));
        s.wrap = int(std::clamp<long long>(get_i(n, v, "wrap", 0), 0, 8192));
        s.text.clear();
        st.in_text = true;
    } else if (std::strcmp(el, "effect") == 0 && st.clip) {
        Effect e;
        e.type = get_s(n, v, "type");
        e.enabled = get_i(n, v, "enabled", 1) != 0;
        st.clip->effects.push_back(e);
        st.effect = &st.clip->effects.back();
    } else if (std::strcmp(el, "key") == 0 && st.clip) {
        const std::string prop = get_s(n, v, "p");
        const auto &props = key_properties();
        auto &k = st.clip->keys[prop];
        if (std::find(props.begin(), props.end(), prop) == props.end() || k.size() >= 10000) {
            st.clip->keys.erase(prop);
            if (std::find(props.begin(), props.end(), prop) == props.end())
                return;  // a property this version does not know
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "too many keyframes on a clip");
            return;
        }
        const double val = get_d(n, v, "v", 0);
        if (!std::isfinite(val))
            return;
        k.push_back({get_i(n, v, "t", 0), val});
        std::stable_sort(k.begin(), k.end(), [](const Key &a, const Key &b) { return a.t < b.t; });
    } else if (std::strcmp(el, "grade") == 0 && st.clip) {
        Grade &gd = st.clip->grade;
        gd.enabled = get_i(n, v, "enabled", 1) != 0;
        if (get(n, v, "lut") || get(n, v, "lut-rel"))
            gd.lut = resolve(st, get_s(n, v, "lut"), get_s(n, v, "lut-rel"));
        auto fin = [](double x, double lo, double hi, double d) { return std::isfinite(x) ? std::clamp(x, lo, hi) : d; };
        gd.lut_mix = fin(get_d(n, v, "lut-mix", 1), 0, 1, 1);
        auto four = [&](const char *key, double *out, double lim) {
            const std::string t = get_s(n, v, key);
            gchar **parts = g_strsplit(t.c_str(), " ", 4);
            for (int i = 0; i < 4 && parts && parts[i]; ++i)
                out[i] = fin(g_ascii_strtod(parts[i], nullptr), -lim, lim, 0);
            g_strfreev(parts);
        };
        four("lift", gd.lift, 1);
        four("gamma", gd.gamma, 1);
        four("gain", gd.gain, 1);
        gd.temperature = fin(get_d(n, v, "temperature", 0), -100, 100, 0);
        gd.tint = fin(get_d(n, v, "tint", 0), -100, 100, 0);
        gd.contrast = fin(get_d(n, v, "contrast", 1), 0, 2, 1);
        gd.pivot = fin(get_d(n, v, "pivot", 0.435), 0, 1, 0.435);
        gd.saturation = fin(get_d(n, v, "saturation", 1), 0, 2, 1);
        st.in_grade = true;
    } else if (std::strcmp(el, "curve") == 0 && st.clip && st.in_grade) {
        const int ch = int(get_i(n, v, "ch", -1));
        if (ch < 0 || ch > 3)
            return;
        auto &cv = st.clip->grade.curves[ch];
        cv.clear();
        gchar **pts = g_strsplit(get_s(n, v, "pts").c_str(), " ", 64);
        for (int i = 0; pts && pts[i]; ++i) {
            gchar *comma = std::strchr(pts[i], ',');
            if (!comma)
                continue;
            const double px = g_ascii_strtod(pts[i], nullptr), py = g_ascii_strtod(comma + 1, nullptr);
            if (std::isfinite(px) && std::isfinite(py))
                cv.push_back({std::clamp(px, 0.0, 1.0), std::clamp(py, 0.0, 1.0)});
        }
        g_strfreev(pts);
        std::sort(cv.begin(), cv.end());
    } else if (std::strcmp(el, "interpret") == 0 && st.clip) {
        Interpret &in = st.clip->interp;
        in.space = int(std::clamp<long long>(get_i(n, v, "space", 0), 0, 5));
        in.range = int(std::clamp<long long>(get_i(n, v, "range", 0), 0, 2));
        const double f = get_d(n, v, "fps", 0);
        in.fps = std::isfinite(f) && f > 0 && f <= 1000 ? f : 0;
        in.field = int(std::clamp<long long>(get_i(n, v, "field", 0), 0, 4));
        in.motion = int(std::clamp<long long>(get_i(n, v, "motion", 0), 0, 2));
    } else if (std::strcmp(el, "param") == 0 && st.effect) {
        st.effect->params[get_s(n, v, "name")] = get_d(n, v, "value", 0);
    }
    // Unknown elements are skipped, so newer files with extra data still open.
}

void on_end(GMarkupParseContext *, const gchar *el, gpointer data, GError **) {
    auto &st = *static_cast<ParseState *>(data);
    if (std::strcmp(el, "track") == 0) {
        st.track = nullptr;
        st.clip = nullptr;
    } else if (std::strcmp(el, "sequence") == 0) {
        st.sequence = -1;
    } else if (std::strcmp(el, "clip") == 0) {
        st.clip = nullptr;
        st.effect = nullptr;
    } else if (std::strcmp(el, "effect") == 0) {
        st.effect = nullptr;
    } else if (std::strcmp(el, "grade") == 0) {
        st.in_grade = false;
    } else if (std::strcmp(el, "text") == 0) {
        st.in_text = false;
    }
}

void on_text(GMarkupParseContext *, const gchar *text, gsize len, gpointer data, GError **) {
    auto &st = *static_cast<ParseState *>(data);
    if (st.in_text && st.clip)
        st.clip->text.text.append(text, len);
}

}  // namespace

bool project_from_xml(const std::string &xml, const std::string &base_dir, Project &out, std::string *error,
                      std::vector<std::string> *missing) {
    Project p;
    p.tracks.reserve(64);  // pointers into tracks stay valid while parsing
    ParseState st;
    st.project = &p;
    st.base = base_dir;
    st.missing = missing;
    // Clips are pushed into track vectors; keep their pointers valid by
    // reserving a generous size per track as it opens.
    GMarkupParser parser = {};
    parser.start_element = [](GMarkupParseContext *ctx, const gchar *el, const gchar **n, const gchar **v,
                              gpointer data, GError **err) {
        auto &s = *static_cast<ParseState *>(data);
        if (std::strcmp(el, "track") == 0 && s.project->tracks.size() >= s.project->tracks.capacity()) {
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "too many tracks");
            return;
        }
        on_start(ctx, el, n, v, data, err);
        if (std::strcmp(el, "track") == 0 && s.track)
            s.track->clips.reserve(4096);
        if (std::strcmp(el, "clip") == 0 && s.track && s.track->clips.size() > 4096)
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "too many clips on a track");
        if (std::strcmp(el, "clip") == 0 && s.clip)
            s.clip->effects.reserve(64);
        if (std::strcmp(el, "effect") == 0 && s.clip && s.clip->effects.size() > 64)
            g_set_error(err, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "too many effects on a clip");
    };
    parser.end_element = on_end;
    parser.text = on_text;
    GMarkupParseContext *ctx = g_markup_parse_context_new(&parser, GMarkupParseFlags(0), &st, nullptr);
    GError *err = nullptr;
    bool ok = g_markup_parse_context_parse(ctx, xml.data(), gssize(xml.size()), &err) &&
              g_markup_parse_context_end_parse(ctx, &err);
    g_markup_parse_context_free(ctx);
    if (!ok) {
        if (error)
            *error = err ? err->message : "unreadable project";
        if (err)
            g_error_free(err);
        return false;
    }
    if (!st.seen_root) {
        if (error)
            *error = "not a Lunduke Video Editor project";
        return false;
    }
    auto tidy_tracks = [](std::vector<Track> &tracks) {
        for (auto &t : tracks) {
            std::stable_sort(t.clips.begin(), t.clips.end(),
                             [](const Clip &a, const Clip &b) { return a.start < b.start; });
            t.clips.shrink_to_fit();
            for (auto &c : t.clips)
                c.effects.shrink_to_fit();
        }
    };
    auto drop_broken_links = [](std::vector<Track> &tracks) {
        auto find = [&](int id) -> const Clip * {
            for (const Track &t : tracks)
                for (const Clip &c : t.clips)
                    if (c.id == id)
                        return &c;
            return nullptr;
        };
        for (auto &t : tracks)
            for (auto &c : t.clips)
                if (c.link) {
                    const Clip *q = find(c.link);
                    if (!q || q->link != c.id)
                        c.link = 0;
                }
    };
    tidy_tracks(p.tracks);
    drop_broken_links(p.tracks);
    for (Sequence &s : p.sequences) {
        tidy_tracks(s.tracks);
        drop_broken_links(s.tracks);
    }
    p.set_next_id(st.max_id + 1);
    // One volume control: older projects could also have a Volume (dB)
    // effect, which multiplied the clip volume. Fold it into the clip's
    // volume (up to 400 %, +12 dB) and drop the effect.
    fold_volume_effects(p);
    const std::string problem = p.validate();
    if (!problem.empty()) {
        if (error)
            *error = "the project file is damaged (" + problem + ")";
        return false;
    }
    p.touch();
    out = std::move(p);
    return true;
}

bool save_project(const Project &project, const std::string &path, std::string *error) {
    // Refuse to write a project that load_project would reject (overlaps in
    // a stored sequence, nested cycles, …). Autosave uses this path too, so
    // a damaged in-memory state cannot replace a loadable file.
    if (const std::string problem = project.validate(); !problem.empty()) {
        if (error)
            *error = "cannot save: " + problem;
        return false;
    }
    const std::string xml = project_to_xml(project, dir_of(path));
    GError *err = nullptr;
    // g_file_set_contents writes a temporary file and renames it over the
    // old one, so the old project survives a crash or a full disk.
    if (!g_file_set_contents(path.c_str(), xml.data(), gssize(xml.size()), &err)) {
        if (error)
            *error = err ? err->message : "cannot save";
        if (err)
            g_error_free(err);
        return false;
    }
    return true;
}

bool load_project(const std::string &path, Project &out, std::string *error, std::vector<std::string> *missing) {
    gchar *data = nullptr;
    gsize len = 0;
    GError *err = nullptr;
    if (!g_file_get_contents(path.c_str(), &data, &len, &err)) {
        if (error)
            *error = err ? err->message : "cannot read";
        if (err)
            g_error_free(err);
        return false;
    }
    std::string xml(data, len);
    g_free(data);
    return project_from_xml(xml, dir_of(path), out, error, missing);
}

}  // namespace lve
