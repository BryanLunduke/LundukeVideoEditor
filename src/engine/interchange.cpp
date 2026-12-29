// SPDX-License-Identifier: GPL-3.0-or-later
#include "interchange.hpp"

#include "media.hpp"

#include <glib.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <tuple>

namespace lve {

namespace {

int nominal_rate(const Project &p) { return std::max(1, int(std::lround(p.fps()))); }

long long frames_of(const Project &p, Micros t) { return (long long)std::llround(double(t) * p.fps() / kSecond); }

constexpr long long kHour = 3600;

bool media_clip(const Clip &c) { return c.kind == ClipKind::Media || c.kind == ClipKind::Image; }

std::string basename_of(const std::string &path) {
    gchar *b = g_path_get_basename(path.c_str());
    std::string s = b;
    g_free(b);
    return s;
}

std::string file_url(const std::string &path) {
    if (path.empty() || !g_path_is_absolute(path.c_str()))
        return path;
    gchar *u = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    std::string s = u ? u : path;
    g_free(u);
    return s;
}

std::string xml_escape(const std::string &s) {
    gchar *e = g_markup_escape_text(s.c_str(), -1);
    std::string r = e;
    g_free(e);
    return r;
}

std::string json_escape(const std::string &s) {
    std::string r;
    for (unsigned char c : s) {
        switch (c) {
        case '"': r += "\\\""; break;
        case '\\': r += "\\\\"; break;
        case '\n': r += "\\n"; break;
        case '\r': r += "\\r"; break;
        case '\t': r += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                r += b;
            } else {
                r += char(c);
            }
        }
    }
    return r;
}

// One line of an EDL comment: no line breaks.
std::string one_line(std::string s) {
    for (char &c : s)
        if (c == '\n' || c == '\r')
            c = ' ';
    return s;
}

std::string edl_channel(const Track &t) { return t.kind == TrackKind::Audio ? "AA" : "V"; }

}  // namespace

std::string frames_to_tc(long long f, int rate, bool drop) {
    if (f < 0)
        f = 0;
    char sep = ':';
    if (drop && (rate == 30 || rate == 60)) {
        const long long d = rate == 30 ? 2 : 4;
        const long long per_min = rate * 60 - d, per10 = per_min * 10 + d;
        const long long tens = f / per10, m = f % per10;
        f += d * 9 * tens + (m > d ? d * ((m - d) / per_min) : 0);
        sep = ';';
    }
    const long long secs = f / rate;
    char buf[40];
    std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld%c%02lld", secs / 3600, (secs / 60) % 60, secs % 60, sep, f % rate);
    return buf;
}

long long tc_to_frames(const std::string &tc, int rate, bool drop) {
    int h = 0, m = 0, s = 0, fr = 0;
    char a, b, c;
    if (std::sscanf(tc.c_str(), "%d%c%d%c%d%c%d", &h, &a, &m, &b, &s, &c, &fr) != 7)
        return -1;
    long long f = ((long long)h * 3600 + m * 60 + s) * rate + fr;
    if ((drop || c == ';' || c == ',') && (rate == 30 || rate == 60)) {
        const long long d = rate == 30 ? 2 : 4;
        const long long mins = 60LL * h + m;
        f -= d * (mins - mins / 10);
    }
    return f;
}

std::vector<int> edl_tracks(const Project &p) {
    std::vector<int> r;
    for (const Track &t : p.tracks)
        if (!t.captions && std::any_of(t.clips.begin(), t.clips.end(), media_clip))
            r.push_back(t.id);
    return r;
}

// ---------------------------------------------------------------- nested sequences

namespace {

// The sequence a nested clip plays, opened (ids are the project's own).
const Project *nested_view(const Project &p, int seq, std::map<int, Project> &views) {
    auto it = views.find(seq);
    if (it == views.end()) {
        Project v = p.with_sequence_open(seq);
        if (v.sequence_id != seq)
            return nullptr;
        it = views.emplace(seq, std::move(v)).first;
    }
    return &it->second;
}

struct Flat {
    Clip clip;
    std::string from;  // "Reel 1" or "Reel 1 > Inner"
    std::string not_carried;
};

// The clips of one kind a nested clip `n` shows, laid on the parent's
// timeline: for picture the top full-frame layer at each moment (the top
// layer if none fills the frame), for sound the first sound track with a
// clip. Nested sequences inside are flattened too. Source in points and
// speeds are combined, so each piece points at its file directly.
void flatten_nested(const Project &p, const Clip &n, bool picture, const std::string &from, std::vector<Flat> &out,
                    int depth) {
    const int seq = sequence_of(n.path);
    if (!seq || depth > 16)
        return;
    const Project v = p.with_sequence_open(seq);
    if (v.sequence_id != seq)
        return;
    const std::string name = from.empty() ? v.sequence_name : from + " > " + v.sequence_name;
    const bool frozen = n.hold > 0;
    const Micros a = n.in;
    const Micros b = frozen ? n.in + 1 : n.in + n.source_span(n.duration());
    std::vector<const Track *> order;
    if (picture) {
        for (auto it = v.tracks.rbegin(); it != v.tracks.rend(); ++it)
            if (it->picture() && !it->hidden && !it->captions)
                order.push_back(&*it);
    } else {
        for (const Track &t : v.tracks)
            if (t.kind == TrackKind::Audio && !t.muted)
                order.push_back(&t);
    }
    int used_tracks = 0;
    for (const Track *t : order)
        used_tracks += std::any_of(t->clips.begin(), t->clips.end(),
                                   [&](const Clip &c) { return media_clip(c) && c.start < b && c.end() > a; });
    const std::string note =
        used_tracks > 1 ? (picture ? "lower picture layers of " : "other sound tracks of ") + v.sequence_name : "";
    auto pick = [&](Micros x) -> const Clip * {
        const Clip *any = nullptr;
        for (const Track *t : order)
            for (const Clip &c : t->clips)
                if (media_clip(c) && c.covers(x)) {
                    if (!picture || (c.fit && c.xf.opacity >= 0.999))
                        return &c;
                    if (!any)
                        any = &c;
                }
        return any;
    };
    std::vector<Micros> cuts{a, b};
    for (const Track *t : order)
        for (const Clip &c : t->clips)
            for (Micros x : {c.start, c.end()})
                if (x > a && x < b)
                    cuts.push_back(x);
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    // Pieces [x0, x1) of nested time, one clip each (merged while the same).
    std::vector<std::tuple<Micros, Micros, const Clip *>> pieces;
    for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
        const Clip *c = pick(cuts[i]);
        if (!c)
            continue;
        if (!pieces.empty() && std::get<2>(pieces.back()) == c && std::get<1>(pieces.back()) == cuts[i])
            std::get<1>(pieces.back()) = cuts[i + 1];
        else
            pieces.emplace_back(cuts[i], cuts[i + 1], c);
    }
    bool first = true;
    for (const auto &[x0, x1, c] : pieces) {
        Clip x = *c;
        x.id = 0;
        x.link = x.pair = 0;
        x.in = c->source_time(x0);
        if (frozen) {
            x.start = n.start;
            x.hold = n.duration();
            x.speed = 1.0;
            x.out = x.in + 1;
        } else {
            const auto map = [&](Micros t) {
                return std::min(n.end(), n.start + (n.speed == 1.0 ? t - a : Micros(std::llround(double(t - a) / n.speed))));
            };
            const Micros r0 = map(x0), r1 = map(x1);
            if (r1 <= r0)
                continue;
            x.start = r0;
            if (c->hold > 0) {
                x.hold = r1 - r0;
            } else {
                x.hold = 0;
                x.speed = c->speed * n.speed;
                x.out = x.in + (x.speed == 1.0 ? r1 - r0 : Micros(std::llround(double(r1 - r0) * x.speed)));
            }
        }
        // The nested clip's own transition leads into its first piece; a
        // cut inside the sequence keeps its transition.
        if (first && x0 == a) {
            x.transition = n.transition;
            x.transition_type = n.transition_type;
        } else if (x0 != c->start) {
            x.transition = 0;
        }
        first = false;
        if (is_sequence_path(x.path)) {
            std::vector<Flat> inner;
            flatten_nested(v, x, picture, name, inner, depth + 1);
            for (Flat &f : inner) {
                if (f.not_carried.empty())
                    f.not_carried = note;
                out.push_back(std::move(f));
            }
        } else {
            out.push_back({std::move(x), name, note});
        }
    }
}

// p with every nested clip replaced by the clips it shows (EDL).
Project flatten_project(const Project &p, std::map<int, const Flat *> &info, std::vector<Flat> &store) {
    Project f = p;
    store.clear();
    std::vector<std::pair<int, std::size_t>> placed;  // track index, first piece
    int next = 1 << 28;
    for (std::size_t ti = 0; ti < f.tracks.size(); ++ti) {
        Track &t = f.tracks[ti];
        if (std::none_of(t.clips.begin(), t.clips.end(), [](const Clip &c) { return is_sequence_path(c.path); }))
            continue;
        std::vector<Clip> clips;
        for (const Clip &c : t.clips) {
            if (!is_sequence_path(c.path)) {
                clips.push_back(c);
                continue;
            }
            std::vector<Flat> parts;
            flatten_nested(p, c, t.picture(), "", parts, 0);
            for (Flat &x : parts) {
                x.clip.id = next++;
                clips.push_back(x.clip);
                store.push_back(std::move(x));
            }
        }
        t.clips = std::move(clips);
    }
    for (const Flat &x : store)
        info[x.clip.id] = &x;
    return f;
}

}  // namespace

// ---------------------------------------------------------------- EDL

std::string export_edl(const Project &orig, int track_id, const std::string &title, bool markers) {
    // Nested sequences go in as the clips they show, with their own source
    // timecode (see flatten_nested).
    std::vector<Flat> store;
    std::map<int, const Flat *> nested;
    store.reserve(4096);
    const Project flat = flatten_project(orig, nested, store);
    const Project &p = flat;
    const Track *t = p.track(track_id);
    std::ostringstream o;
    const int rate = nominal_rate(p);
    const long long base = kHour * rate;
    o << "TITLE: " << one_line(title) << "\n";
    o << "FCM: NON-DROP FRAME\n\n";
    if (!t)
        return o.str();
    const std::string ch = edl_channel(*t);
    int n = 0;
    std::vector<Marker> marks = markers ? p.markers : std::vector<Marker>{};
    auto rec = [&](Micros x) { return frames_to_tc(base + frames_of(p, x), rate); };
    auto src = [&](long long f) { return frames_to_tc(f, rate); };
    char line[256];
    std::set<std::string> noted;
    for (std::size_t i = 0; i < t->clips.size(); ++i) {
        const Clip &c = t->clips[i];
        if (!media_clip(c)) {
            o << "* NOT CARRIED: " << (c.kind == ClipKind::Text ? "title" : "adjustment layer") << " at "
              << rec(c.start) << " (" << one_line(c.kind == ClipKind::Text ? c.text.text : c.name) << ")\n";
            continue;
        }
        ++n;
        const long long rin = frames_of(p, c.start), rout = frames_of(p, c.end());
        const long long dur = std::max(1LL, rout - rin);
        const long long sin = c.kind == ClipKind::Image ? 0 : frames_of(p, c.in);
        // CMX: source out is in + record length; M2 gives the real speed.
        const long long sout = sin + dur;
        const char *reel = "AX";
        const Clip *prev = c.transition > 0 ? p.previous_adjacent(c.id) : nullptr;
        if (prev && media_clip(*prev)) {
            // A transition from the clip before: a zero-length cut on its
            // out point, then the effect into this clip.
            const long long pout = frames_of(p, prev->source_time(prev->end() - 1) + 1);
            std::snprintf(line, sizeof line, "%03d  %-8s %-5s C        %s %s %s %s\n", n, reel, ch.c_str(),
                          src(pout).c_str(), src(pout).c_str(), rec(c.start).c_str(), rec(c.start).c_str());
            o << line;
            const long long len = std::max(1LL, frames_of(p, c.transition));
            const std::string eff = c.transition_type == TransitionType::Wipe ? "W001" : "D   ";
            std::snprintf(line, sizeof line, "%03d  %-8s %-5s %s %03lld %s %s %s %s\n", n, reel, ch.c_str(), eff.c_str(),
                          len, src(sin).c_str(), src(sout).c_str(), rec(c.start).c_str(), rec(c.end()).c_str());
            o << line;
            o << "* FROM CLIP NAME: " << one_line(prev->name) << "\n";
            o << "* TO CLIP NAME: " << one_line(c.name) << "\n";
            if (c.transition_type != TransitionType::Crossfade && c.transition_type != TransitionType::Wipe)
                o << "* EFFECT NAME: " << transition_name(c.transition_type) << "\n";
        } else {
            std::snprintf(line, sizeof line, "%03d  %-8s %-5s C        %s %s %s %s\n", n, reel, ch.c_str(),
                          src(sin).c_str(), src(sout).c_str(), rec(c.start).c_str(), rec(c.end()).c_str());
            o << line;
            o << "* FROM CLIP NAME: " << one_line(c.name) << "\n";
        }
        if (c.hold > 0 || c.speed != 1.0) {
            const double fps = c.hold > 0 ? 0.0 : c.speed * p.fps();
            std::snprintf(line, sizeof line, "M2   %-8s %05.1f                %s\n", reel, fps, src(sin).c_str());
            o << line;
        }
        o << "* SOURCE FILE: " << one_line(c.path) << "\n";
        if (auto it = nested.find(c.id); it != nested.end()) {
            o << "* FROM SEQUENCE: " << one_line(it->second->from) << "\n";
            if (!it->second->not_carried.empty() && noted.insert(it->second->not_carried).second)
                o << "* NOT CARRIED: " << one_line(it->second->not_carried) << "\n";
        }
        if (!c.effects.empty() || !c.grade.identity() || !c.keys.empty())
            o << "* NOT CARRIED: effects, grade and keyframes\n";
        for (auto it = marks.begin(); it != marks.end();) {
            if (it->time >= c.start && it->time < c.end()) {
                o << "* LOC: " << rec(it->time) << " YELLOW  " << one_line(it->name.empty() ? "Marker" : it->name) << "\n";
                it = marks.erase(it);
            } else {
                ++it;
            }
        }
        o << "\n";
    }
    return o.str();
}

// ---------------------------------------------------------------- FCPXML

namespace {

std::string fcp_time(const Project &p, long long frames) {
    long long num = frames * p.fps_den, den = p.fps_num;
    const long long g = std::gcd(std::llabs(num), den);
    if (g > 1) {
        num /= g;
        den /= g;
    }
    if (den == 1)
        return std::to_string(num) + "s";
    return std::to_string(num) + "/" + std::to_string(den) + "s";
}

struct Fcp {
    const Project &root;
    std::map<int, Project> views;
    std::map<std::string, std::string> asset_id;
    std::vector<std::string> assets;
    std::map<int, std::string> media_id;  // nested sequence -> compound clip
    std::vector<int> media;               // inner ones first
    int next = 2;

    // Assets and compound clips used by these tracks (and inside them).
    void collect(const std::vector<Track> &tracks, int depth) {
        for (const Track &t : tracks)
            for (const Clip &c : t.clips) {
                if (!media_clip(c))
                    continue;
                if (const int s = sequence_of(c.path)) {
                    if (media_id.count(s) || depth > 16)
                        continue;
                    const Project *v = nested_view(root, s, views);
                    if (!v)
                        continue;
                    collect(v->tracks, depth + 1);
                    media_id[s] = "r" + std::to_string(next++);
                    media.push_back(s);
                } else if (!asset_id.count(c.path)) {
                    asset_id[c.path] = "r" + std::to_string(next++);
                    assets.push_back(c.path);
                }
            }
    }
    Micros asset_length(const std::string &path) {
        const MediaItem *m = root.media_item(path);
        Micros len = m ? m->duration : 0;
        if (len > 0)
            return len;
        auto scan = [&](const std::vector<Track> &tracks) {
            for (const Track &t : tracks)
                for (const Clip &c : t.clips)
                    if (c.path == path)
                        len = std::max(len, std::max(c.source_length, c.out));
        };
        scan(root.tracks);
        for (auto &kv : views)
            scan(kv.second.tracks);
        return len;
    }

    // Each track a connected storyline in a gap: picture on lanes 1, 2, ...
    // from the bottom, sound on -1, -2, ...
    void lanes(std::ostream &o, const Project &p, const std::string &ind) {
        int vlane = 0, alane = 0;
        for (const Track &t : p.tracks) {
            if (!std::any_of(t.clips.begin(), t.clips.end(), media_clip))
                continue;
            const bool audio = t.kind == TrackKind::Audio;
            const int lane = audio ? -(++alane) : ++vlane;
            o << ind << "<spine lane=\"" << lane << "\" offset=\"0s\" name=\"" << xml_escape(t.name) << "\">\n";
            long long at = 0;  // frames
            const Clip *last = nullptr;
            for (const Clip &c : t.clips) {
                if (!media_clip(c))
                    continue;
                const long long s = frames_of(p, c.start), e = std::max(s + 1, frames_of(p, c.end()));
                if (s > at) {
                    o << ind << "  <gap name=\"Gap\" offset=\"" << fcp_time(p, at) << "\" start=\"0s\" duration=\""
                      << fcp_time(p, s - at) << "\"/>\n";
                } else if (last && c.transition > 0 && p.previous_adjacent(c.id) == last) {
                    const long long len = std::max(1LL, frames_of(p, c.transition));
                    o << ind << "  <transition name=\"Cross Dissolve\" offset=\"" << fcp_time(p, s) << "\" duration=\""
                      << fcp_time(p, len) << "\"><filter-video ref=\"rx\" name=\"Cross Dissolve\"/></transition>\n";
                }
                const bool retimed = c.hold > 0 || c.speed != 1.0;
                const long long in = c.kind == ClipKind::Image ? 0 : frames_of(p, c.in);
                const int seq = sequence_of(c.path);
                const char *el = seq ? "ref-clip" : "asset-clip";
                o << ind << "  <" << el << " ref=\"" << (seq ? media_id[seq] : asset_id[c.path]) << "\" name=\""
                  << xml_escape(c.name) << "\" offset=\"" << fcp_time(p, s) << "\" start=\""
                  << (retimed ? "0s" : fcp_time(p, in)) << "\" duration=\"" << fcp_time(p, e - s) << "\" srcEnable=\""
                  << (audio ? "audio" : "video") << "\">\n";
                if (audio && c.volume != 1.0)
                    o << ind << "    <adjust-volume amount=\"" << (c.volume > 0 ? 20 * std::log10(c.volume) : -96.0)
                      << "dB\"/>\n";
                if (retimed) {
                    const long long out = c.hold > 0 ? in : frames_of(p, c.out);
                    o << ind << "    <timeMap>\n";
                    o << ind << "      <timept time=\"0s\" value=\"" << fcp_time(p, in) << "\" interp=\"linear\"/>\n";
                    o << ind << "      <timept time=\"" << fcp_time(p, e - s) << "\" value=\"" << fcp_time(p, out)
                      << "\" interp=\"linear\"/>\n";
                    o << ind << "    </timeMap>\n";
                }
                o << ind << "  </" << el << ">\n";
                at = e;
                last = &c;
            }
            o << ind << "</spine>\n";
        }
    }

    void sequence(std::ostream &o, const Project &p, const std::string &ind) {
        const long long total = frames_of(p, p.duration());
        o << ind << "<sequence format=\"r1\" duration=\"" << fcp_time(p, total)
          << "\" tcStart=\"0s\" tcFormat=\"NDF\" audioLayout=\"stereo\" audioRate=\""
          << (p.sample_rate == 44100 ? "44.1k" : "48k") << "\">\n";
        o << ind << "  <spine>\n";
        o << ind << "    <gap name=\"Gap\" offset=\"0s\" start=\"0s\" duration=\"" << fcp_time(p, std::max(1LL, total))
          << "\">\n";
        lanes(o, p, ind + "      ");
        for (const Marker &m : p.markers)
            o << ind << "      <marker start=\"" << fcp_time(p, frames_of(p, m.time)) << "\" duration=\""
              << fcp_time(p, 1) << "\" value=\"" << xml_escape(m.name.empty() ? "Marker" : m.name) << "\"/>\n";
        o << ind << "    </gap>\n" << ind << "  </spine>\n" << ind << "</sequence>\n";
    }
};

}  // namespace

std::string export_fcpxml(const Project &p, const std::string &name) {
    std::ostringstream o;
    Fcp f{p, {}, {}, {}, {}, {}};
    f.collect(p.tracks, 0);
    o << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE fcpxml>\n<fcpxml version=\"1.9\">\n  <resources>\n";
    o << "    <format id=\"r1\" frameDuration=\"" << fcp_time(p, 1) << "\" width=\"" << p.width << "\" height=\""
      << p.height << "\"/>\n";
    for (const std::string &path : f.assets) {
        const MediaItem *m = p.media_item(path);
        const Micros len = f.asset_length(path);
        bool v = true, a = true;
        if (m) {
            v = m->type != MediaType::Audio;
            a = m->has_audio;
        }
        o << "    <asset id=\"" << f.asset_id[path] << "\" name=\"" << xml_escape(m ? m->name : basename_of(path))
          << "\" start=\"0s\" duration=\"" << fcp_time(p, frames_of(p, len)) << "\" hasVideo=\"" << (v ? 1 : 0)
          << "\" hasAudio=\"" << (a ? 1 : 0) << "\"";
        if (v)
            o << " format=\"r1\"";
        if (a)
            o << " audioSources=\"1\" audioChannels=\"2\" audioRate=\"" << p.sample_rate << "\"";
        o << ">\n      <media-rep kind=\"original-media\" src=\"" << xml_escape(file_url(path)) << "\"/>\n    </asset>\n";
    }
    o << "    <effect id=\"rx\" name=\"Cross Dissolve\" uid=\"FxPlug:4731E73A-8DAC-4113-9A30-AE85B1761265\"/>\n";
    // Nested sequences: compound clips (a media holding the sequence),
    // the ones inside others first.
    for (int s : f.media) {
        const Project &v = f.views.at(s);
        o << "    <media id=\"" << f.media_id[s] << "\" name=\"" << xml_escape(v.sequence_name) << "\">\n";
        f.sequence(o, v, "      ");
        o << "    </media>\n";
    }
    o << "  </resources>\n  <library>\n    <event name=\"Lunduke Video Editor\">\n";
    o << "      <project name=\"" << xml_escape(name) << "\">\n";
    f.sequence(o, p, "        ");
    o << "      </project>\n    </event>\n  </library>\n</fcpxml>\n";
    return o.str();
}

// ---------------------------------------------------------------- OTIO

namespace {

std::string rt(double value, double rate) {
    char b[160];
    std::snprintf(b, sizeof b, "{\"OTIO_SCHEMA\": \"RationalTime.1\", \"rate\": %.6g, \"value\": %.6f}", rate, value);
    return b;
}

std::string range(double start, double dur, double rate) {
    return "{\"OTIO_SCHEMA\": \"TimeRange.1\", \"duration\": " + rt(dur, rate) + ", \"start_time\": " + rt(start, rate) + "}";
}

struct Otio {
    const Project &root;
    std::map<int, Project> views;
    double rate;

    double F(const Project &p, Micros t) const { return double(frames_of(p, t)); }

    static std::string speed_effects(const Clip &c) {
        if (c.hold > 0)
            return "{\"OTIO_SCHEMA\": \"FreezeFrame.1\", \"name\": \"\", \"effect_name\": \"FreezeFrame\", \"metadata\": {}, "
                   "\"time_scalar\": 0.0}";
        if (c.speed != 1.0) {
            std::ostringstream o;
            o << "{\"OTIO_SCHEMA\": \"LinearTimeWarp.1\", \"name\": \"\", \"effect_name\": \"LinearTimeWarp\", "
                 "\"metadata\": {}, \"time_scalar\": "
              << c.speed << "}";
            return o.str();
        }
        return "";
    }

    // The tracks of p (picture bottom first, then sound), as a Stack's children.
    // kind: 0 all, 1 picture only, 2 sound only.
    void tracks(std::ostream &o, const Project &p, int kind, const std::string &ind, int depth) {
        std::vector<const Track *> order;
        for (const Track &t : p.tracks)
            if (t.picture() && kind != 2)
                order.push_back(&t);
        for (const Track &t : p.tracks)
            if (!t.picture() && kind != 1)
                order.push_back(&t);
        bool tfirst = true;
        for (const Track *t : order) {
            if (!std::any_of(t->clips.begin(), t->clips.end(), media_clip))
                continue;
            o << (tfirst ? "\n" : ",\n") << ind << "{\"OTIO_SCHEMA\": \"Track.1\", \"name\": \"" << json_escape(t->name)
              << "\", \"kind\": \"" << (t->kind == TrackKind::Audio ? "Audio" : "Video")
              << "\", \"metadata\": {}, \"source_range\": null, \"effects\": [], \"markers\": [], \"enabled\": "
              << (t->hidden || t->muted ? "false" : "true") << ",\n" << ind << "  \"children\": [";
            tfirst = false;
            double at = 0;
            bool cfirst = true;
            const Clip *last = nullptr;
            auto sep = [&] {
                o << (cfirst ? "\n" : ",\n");
                cfirst = false;
            };
            for (const Clip &c : t->clips) {
                if (!media_clip(c))
                    continue;
                const double s = F(p, c.start), e = std::max(s + 1, F(p, c.end()));
                if (s > at) {
                    sep();
                    o << ind << "    {\"OTIO_SCHEMA\": \"Gap.1\", \"name\": \"\", \"metadata\": {}, \"effects\": [], "
                                "\"markers\": [], \"enabled\": true, \"source_range\": "
                      << range(0, s - at, rate) << "}";
                } else if (last && c.transition > 0 && p.previous_adjacent(c.id) == last) {
                    // Into this clip from the cut on: the outgoing clip runs on
                    // past its out point (out_offset), nothing before the cut.
                    sep();
                    const char *type = c.transition_type == TransitionType::Wipe ? "SMPTE_Wipe" : "SMPTE_Dissolve";
                    o << ind << "    {\"OTIO_SCHEMA\": \"Transition.1\", \"name\": \"" << transition_name(c.transition_type)
                      << "\", \"metadata\": {}, \"transition_type\": \"" << type << "\", \"in_offset\": " << rt(0, rate)
                      << ", \"out_offset\": " << rt(std::max(1.0, F(p, c.transition)), rate) << "}";
                }
                sep();
                const double in = c.kind == ClipKind::Image ? 0 : F(p, c.in);
                const std::string fx = speed_effects(c);
                const int seq = sequence_of(c.path);
                const Project *v = seq && depth < 16 ? nested_view(root, seq, views) : nullptr;
                if (v) {
                    // A nested sequence: a Stack of its tracks (the picture ones
                    // on a picture track, the sound ones on a sound track).
                    o << ind << "    {\"OTIO_SCHEMA\": \"Stack.1\", \"name\": \"" << json_escape(c.name)
                      << "\", \"metadata\": {\"lunduke-video-editor\": {\"sequence\": " << seq << "}}, \"enabled\": true, "
                      << "\"markers\": [], \"source_range\": " << range(in, e - s, rate) << ", \"effects\": [" << fx
                      << "],\n" << ind << "     \"children\": [";
                    tracks(o, *v, t->kind == TrackKind::Audio ? 2 : 1, ind + "      ", depth + 1);
                    o << "]}";
                } else {
                    const MediaItem *m = root.media_item(c.path);
                    const double avail =
                        m && m->duration > 0 ? F(p, m->duration) : (c.source_length > 0 ? F(p, c.source_length) : 0);
                    o << ind << "    {\"OTIO_SCHEMA\": \"Clip.1\", \"name\": \"" << json_escape(c.name)
                      << "\", \"metadata\": {}, \"enabled\": true, \"markers\": [], \"source_range\": "
                      << range(in, e - s, rate) << ",\n"
                      << ind << "     \"media_reference\": {\"OTIO_SCHEMA\": \"ExternalReference.1\", \"name\": \""
                      << json_escape(basename_of(c.path)) << "\", \"metadata\": {}, \"available_range\": "
                      << (avail > 0 ? range(0, avail, rate) : std::string("null")) << ", \"target_url\": \""
                      << json_escape(file_url(c.path)) << "\"},\n"
                      << ind << "     \"effects\": [" << fx << "]}";
                }
                at = e;
                last = &c;
            }
            o << "\n" << ind << "  ]}";
        }
    }
};

}  // namespace

std::string export_otio(const Project &p, const std::string &name) {
    Otio x{p, {}, p.fps()};
    std::ostringstream o;
    o << "{\n  \"OTIO_SCHEMA\": \"Timeline.1\",\n  \"name\": \"" << json_escape(name) << "\",\n";
    o << "  \"metadata\": {\"lunduke-video-editor\": {\"width\": " << p.width << ", \"height\": " << p.height << "}},\n";
    o << "  \"global_start_time\": " << rt(0, x.rate) << ",\n";
    o << "  \"tracks\": {\n    \"OTIO_SCHEMA\": \"Stack.1\", \"name\": \"tracks\", \"metadata\": {}, \"source_range\": null, "
         "\"effects\": [], \"enabled\": true,\n    \"markers\": [";
    bool first = true;
    for (const Marker &m : p.markers) {
        o << (first ? "\n" : ",\n") << "      {\"OTIO_SCHEMA\": \"Marker.2\", \"name\": \""
          << json_escape(m.name.empty() ? "Marker" : m.name) << "\", \"metadata\": {}, \"color\": \"YELLOW\", "
          << "\"marked_range\": " << range(x.F(p, m.time), 0, x.rate) << "}";
        first = false;
    }
    o << "],\n    \"children\": [";
    x.tracks(o, p, 0, "      ", 0);
    o << "\n    ]\n  }\n}\n";
    return o.str();
}

// ---------------------------------------------------------------- EDL import

namespace {

struct Event {
    int num = 0;
    std::string reel, channel, kind;
    long long len = 0;  // transition frames
    long long sin = 0, sout = 0, rin = 0, rout = 0;
    std::string name, to_name, file;
    double m2 = -1;  // speed in fps, -1 = none
};

}  // namespace

namespace {

constexpr std::size_t kMaxEdlLine = 4096;

bool edl_timecode(const std::string &s) {
    if (s.size() != 11)
        return false;
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return digit(s[0]) && digit(s[1]) && (s[2] == ':' || s[2] == ';') && digit(s[3]) && digit(s[4]) &&
           (s[5] == ':' || s[5] == ';') && digit(s[6]) && digit(s[7]) &&
           (s[8] == ':' || s[8] == ';' || s[8] == '.' || s[8] == ',') && digit(s[9]) && digit(s[10]);
}

bool edl_kind(const std::string &s) {
    if (s == "C" || s == "D" || s == "K" || s == "KB" || s == "KO")
        return true;
    if (s.size() >= 2 && s[0] == 'W') {
        for (std::size_t i = 1; i < s.size(); ++i)
            if (s[i] < '0' || s[i] > '9')
                return false;
        return true;
    }
    return false;
}

bool all_digits(const std::string &s) {
    if (s.empty())
        return false;
    for (char c : s)
        if (c < '0' || c > '9')
            return false;
    return true;
}

// Digit tokens can be longer than stoi/stoll accept. Parse without throwing.
bool parse_ll(const std::string &s, long long &out) {
    // long long tops out at 19 digits; strtoll still rejects values past LLONG_MAX.
    if (!all_digits(s) || s.size() > 19)
        return false;
    errno = 0;
    char *end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno == ERANGE || !end || *end != '\0')
        return false;
    out = v;
    return true;
}

bool parse_event_num(const std::string &s, int &out) {
    long long v = 0;
    if (!parse_ll(s, v) || v < 0 || v > INT_MAX)
        return false;
    out = int(v);
    return true;
}

std::vector<std::string> edl_tokens(const std::string &line) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : line) {
        if (c == ' ' || c == '\t') {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur += c;
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

bool read_edl_line(std::istream &in, std::string &line, bool &too_long) {
    line.clear();
    too_long = false;
    char c = 0;
    bool any = false;
    while (in.get(c)) {
        any = true;
        if (c == '\n')
            break;
        if (line.size() < kMaxEdlLine)
            line += c;
        else
            too_long = true;
    }
    if (!any && line.empty())
        return false;
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    return true;
}

}  // namespace

bool import_edl(Project &p, const std::string &text, const std::string &edl_dir, EdlReport &rep) try {
    rep = EdlReport{};
    const int rate = nominal_rate(p);
    bool drop = false;
    std::vector<Event> ev;
    std::istringstream in(text);
    std::string line;
    bool any_line = false;
    bool too_long = false;
    while (read_edl_line(in, line, too_long)) {
        if (too_long)
            continue;
        if (line.rfind("FCM:", 0) == 0) {
            drop = line.find("NON") == std::string::npos && line.find("DROP") != std::string::npos;
            continue;
        }
        const auto tok = edl_tokens(line);
        if (tok.size() >= 8 && all_digits(tok[0]) && edl_kind(tok[3])) {
            std::size_t i = 4;
            long long len = 0;
            if (i < tok.size() && all_digits(tok[i]) && i + 4 < tok.size() && edl_timecode(tok[i + 1])) {
                if (!parse_ll(tok[i], len))
                    continue;
                ++i;
            }
            if (i + 3 < tok.size() && edl_timecode(tok[i]) && edl_timecode(tok[i + 1]) && edl_timecode(tok[i + 2]) &&
                edl_timecode(tok[i + 3]) && i + 4 == tok.size()) {
                Event e;
                if (!parse_event_num(tok[0], e.num))
                    continue;
                any_line = true;
                e.reel = tok[1];
                e.channel = tok[2];
                e.kind = tok[3];
                e.len = len;
                e.sin = tc_to_frames(tok[i], rate, drop);
                e.sout = tc_to_frames(tok[i + 1], rate, drop);
                e.rin = tc_to_frames(tok[i + 2], rate, drop);
                e.rout = tc_to_frames(tok[i + 3], rate, drop);
                ev.push_back(e);
                continue;
            }
        }
        if (tok.size() == 4 && tok[0] == "M2" && edl_timecode(tok[3])) {
            char *end = nullptr;
            const double speed = std::strtod(tok[2].c_str(), &end);
            if (end && end != tok[2].c_str()) {
                for (auto it = ev.rbegin(); it != ev.rend(); ++it)
                    if (it->reel == tok[1]) {
                        it->m2 = speed;
                        break;
                    }
                continue;
            }
        }
        auto comment = [&](const char *key, std::string &out) {
            const std::string k = key;
            const auto pos = line.find(k);
            if (pos == std::string::npos || line.find('*') > pos)
                return false;
            std::string v = line.substr(pos + k.size());
            v.erase(0, v.find_first_not_of(" \t"));
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
                v.pop_back();
            out = v;
            return true;
        };
        if (ev.empty())
            continue;
        std::string v;
        if (comment("FROM CLIP NAME:", v)) {
            // On a dissolve pair the FROM name belongs to the cut before it.
            ev.back().name = v;
        } else if (comment("TO CLIP NAME:", v)) {
            ev.back().to_name = v;
        } else if (comment("SOURCE FILE:", v)) {
            ev.back().file = v;
        }
    }
    if (!any_line) {
        rep.error = "No edit events found: is this a CMX 3600 EDL?";
        return false;
    }

    // Record start: the hour of the first event (01:00:00:00 as zero).
    long long first = -1;
    for (const Event &e : ev)
        if (e.rout > e.rin && (first < 0 || e.rin < first))
            first = e.rin;
    long long base = 0;
    if (first >= 0) {
        const int hour = std::atoi(frames_to_tc(first, rate, drop).c_str());
        char tc[16];
        std::snprintf(tc, sizeof tc, "%02d:00:00:00", hour);
        base = tc_to_frames(tc, rate, drop);
    }

    Project t = p;
    std::map<std::string, int> track_for;  // "V", "A", "A2", ...
    auto track = [&](const std::string &key) {
        auto it = track_for.find(key);
        if (it != track_for.end())
            return it->second;
        const TrackKind kind = key == "V" ? TrackKind::Video : TrackKind::Audio;
        const int id = t.add_track_sorted(kind, "EDL " + key);
        if (id)
            rep.tracks.push_back(id);
        track_for[key] = id;
        return id;
    };
    std::map<std::string, MediaItem> probed;
    auto resolve = [&](const Event &e, const std::string &name, bool &missing) {
        missing = false;
        if (!e.file.empty() && g_file_test(e.file.c_str(), G_FILE_TEST_IS_REGULAR))
            return e.file;
        const std::string want = !name.empty() ? name : basename_of(e.file);
        for (const MediaItem &m : t.media)
            if (!want.empty() && (m.name == want || basename_of(m.path) == want))
                return m.path;
        if (!want.empty()) {
            gchar *f = g_build_filename(edl_dir.c_str(), want.c_str(), nullptr);
            std::string s = f;
            g_free(f);
            if (g_file_test(s.c_str(), G_FILE_TEST_IS_REGULAR))
                return s;
            missing = true;
            return !e.file.empty() ? e.file : s;
        }
        missing = true;
        return std::string();
    };
    auto to_us = [&](long long frames) { return t.frame_time(frames); };
    std::map<int, std::vector<std::pair<int, bool>>> by_num;  // event -> (clip, is_video)
    for (std::size_t i = 0; i < ev.size(); ++i) {
        const Event &e = ev[i];
        if (e.rout <= e.rin)
            continue;  // the zero-length cut before a dissolve
        if (e.kind[0] == 'K' || e.reel == "BL" || e.reel == "BLACK") {
            ++rep.skipped;  // keys and black aren't clips
            continue;
        }
        const std::string name = !e.to_name.empty() ? e.to_name : e.name;
        bool missing = false;
        const std::string path = resolve(e, name, missing);
        if (path.empty()) {
            ++rep.skipped;
            continue;
        }
        MediaItem mi;
        bool have = false;
        if (const MediaItem *b = t.media_item(path)) {
            mi = *b;
            have = true;
        } else if (!missing) {
            auto it = probed.find(path);
            if (it == probed.end()) {
                MediaItem x;
                if (probe_media(path, x, nullptr))
                    it = probed.emplace(path, x).first;
            }
            if (it != probed.end()) {
                mi = it->second;
                have = true;
                t.add_media(mi);
            } else {
                missing = true;
            }
        }
        std::vector<std::string> keys;
        const std::string &chn = e.channel;
        const bool video = chn.find('V') != std::string::npos || chn == "B";
        if (video && (!have || mi.type != MediaType::Audio))
            keys.push_back("V");
        if (chn.find('A') != std::string::npos || chn == "B") {
            if (chn == "A2")
                keys.push_back("A2");
            else
                keys.push_back("A");
        }
        if (keys.empty()) {
            ++rep.skipped;
            continue;
        }
        const long long dur = e.rout - e.rin;
        Clip c;
        c.kind = have && mi.type == MediaType::Image ? ClipKind::Image : ClipKind::Media;
        c.path = path;
        c.name = !name.empty() ? name : basename_of(path);
        c.start = to_us(e.rin - base);
        c.in = c.kind == ClipKind::Image ? 0 : to_us(e.sin);
        c.source_length = have ? mi.duration : 0;
        if (e.m2 == 0) {
            c.hold = to_us(dur);
            c.out = c.in + t.frame_time(1);
        } else if (e.m2 > 0 && std::fabs(e.m2 - rate) > 0.05) {
            c.speed = std::clamp(e.m2 / t.fps(), Project::kMinSpeed, Project::kMaxSpeed);
            c.out = c.in + Micros(std::llround(double(to_us(dur)) * c.speed));
        } else {
            c.out = c.in + to_us(dur);
        }
        if (c.kind == ClipKind::Image) {
            c.out = to_us(dur);
            c.speed = 1.0;
            c.hold = 0;
        }
        if (e.kind == "D" || e.kind[0] == 'W') {
            c.transition = to_us(std::max(1LL, e.len));
            c.transition_type = e.kind[0] == 'W' ? TransitionType::Wipe : TransitionType::Crossfade;
        }
        bool placed = false;
        for (const std::string &k : keys) {
            const int tid = track(k);
            if (!tid)
                continue;
            Clip cc = c;
            if (k != "V" && cc.kind == ClipKind::Image)
                continue;
            const int id = t.add_clip(tid, cc);
            if (!id)
                continue;
            placed = true;
            by_num[int(i)].push_back({id, k == "V"});
        }
        if (!placed) {
            ++rep.skipped;
            continue;
        }
        ++rep.clips;
        if (missing)
            ++rep.missing;
    }
    // Picture and sound from one event go together.
    for (auto &[n, v] : by_num) {
        int vid = 0, aid = 0;
        for (auto [id, isv] : v)
            (isv ? vid : aid) = id;
        if (vid && aid)
            t.link(vid, aid);
    }
    // A transition needs the clip before it, right against it.
    for (Track &tr : t.tracks)
        for (Clip &c : tr.clips)
            if (c.transition > 0 && std::find(rep.tracks.begin(), rep.tracks.end(), tr.id) != rep.tracks.end()) {
                const Clip *prev = t.previous_adjacent(c.id);
                if (!prev)
                    c.transition = 0;
                else
                    c.transition = std::min({c.transition, c.duration(), prev->duration()});
            }
    if (rep.clips == 0) {
        rep.error = "None of the events could be placed.";
        return false;
    }
    const std::string bad = t.validate();
    if (!bad.empty()) {
        rep.error = "The EDL doesn't fit: " + bad;
        return false;
    }
    t.touch();
    p = std::move(t);
    return true;
} catch (const std::exception &e) {
    rep = EdlReport{};
    rep.error = std::string("Couldn't read the EDL: ") + e.what();
    return false;
} catch (...) {
    rep = EdlReport{};
    rep.error = "Couldn't read the EDL.";
    return false;
}

}  // namespace lve
