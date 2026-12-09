// SPDX-License-Identifier: GPL-3.0-or-later
#include "interchange.hpp"

#include "media.hpp"

#include <glib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <regex>
#include <set>
#include <sstream>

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

// ---------------------------------------------------------------- EDL

std::string export_edl(const Project &p, int track_id, const std::string &title, bool markers) {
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

}  // namespace

std::string export_fcpxml(const Project &p, const std::string &name) {
    std::ostringstream o;
    const auto T = [&](Micros t) { return fcp_time(p, frames_of(p, t)); };
    const long long total = frames_of(p, p.duration());
    // Assets: one per file.
    std::map<std::string, std::string> asset_id;
    std::vector<std::string> order;
    for (const Track &t : p.tracks)
        for (const Clip &c : t.clips)
            if (media_clip(c) && !asset_id.count(c.path)) {
                asset_id[c.path] = "r" + std::to_string(asset_id.size() + 2);
                order.push_back(c.path);
            }
    o << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE fcpxml>\n<fcpxml version=\"1.9\">\n  <resources>\n";
    o << "    <format id=\"r1\" frameDuration=\"" << fcp_time(p, 1) << "\" width=\"" << p.width << "\" height=\""
      << p.height << "\"/>\n";
    for (const std::string &path : order) {
        const MediaItem *m = p.media_item(path);
        Micros len = m ? m->duration : 0;
        bool v = true, a = true;
        if (m) {
            v = m->type != MediaType::Audio;
            a = m->has_audio;
        }
        if (len <= 0)
            for (const Track &t : p.tracks)
                for (const Clip &c : t.clips)
                    if (c.path == path)
                        len = std::max(len, std::max(c.source_length, c.out));
        o << "    <asset id=\"" << asset_id[path] << "\" name=\"" << xml_escape(m ? m->name : basename_of(path))
          << "\" start=\"0s\" duration=\"" << T(len) << "\" hasVideo=\"" << (v ? 1 : 0) << "\" hasAudio=\""
          << (a ? 1 : 0) << "\"";
        if (v)
            o << " format=\"r1\"";
        if (a)
            o << " audioSources=\"1\" audioChannels=\"2\" audioRate=\"" << p.sample_rate << "\"";
        o << ">\n      <media-rep kind=\"original-media\" src=\"" << xml_escape(file_url(path)) << "\"/>\n    </asset>\n";
    }
    o << "    <effect id=\"rx\" name=\"Cross Dissolve\" uid=\"FxPlug:4731E73A-8DAC-4113-9A30-AE85B1761265\"/>\n";
    o << "  </resources>\n  <library>\n    <event name=\"Lunduke Video Editor\">\n";
    o << "      <project name=\"" << xml_escape(name) << "\">\n";
    o << "        <sequence format=\"r1\" duration=\"" << fcp_time(p, total) << "\" tcStart=\"0s\" tcFormat=\"NDF\" "
                                                                              "audioLayout=\"stereo\" audioRate=\""
      << (p.sample_rate == 44100 ? "44.1k" : "48k") << "\">\n";
    o << "          <spine>\n";
    o << "            <gap name=\"Gap\" offset=\"0s\" start=\"0s\" duration=\"" << fcp_time(p, std::max(1LL, total)) << "\">\n";
    // Each track is a connected storyline: picture tracks on lanes 1, 2, ...
    // from the bottom, sound tracks on -1, -2, ...
    int vlane = 0, alane = 0;
    for (const Track &t : p.tracks) {
        if (!std::any_of(t.clips.begin(), t.clips.end(), media_clip))
            continue;
        const bool audio = t.kind == TrackKind::Audio;
        const int lane = audio ? -(++alane) : ++vlane;
        o << "              <spine lane=\"" << lane << "\" offset=\"0s\" name=\"" << xml_escape(t.name) << "\">\n";
        long long at = 0;  // frames
        const Clip *last = nullptr;
        for (const Clip &c : t.clips) {
            if (!media_clip(c))
                continue;
            const long long s = frames_of(p, c.start), e = std::max(s + 1, frames_of(p, c.end()));
            if (s > at) {
                o << "                <gap name=\"Gap\" offset=\"" << fcp_time(p, at) << "\" start=\"0s\" duration=\""
                  << fcp_time(p, s - at) << "\"/>\n";
            } else if (last && c.transition > 0 && p.previous_adjacent(c.id) == last) {
                const long long len = std::max(1LL, frames_of(p, c.transition));
                o << "                <transition name=\"Cross Dissolve\" offset=\"" << fcp_time(p, s) << "\" duration=\""
                  << fcp_time(p, len) << "\"><filter-video ref=\"rx\" name=\"Cross Dissolve\"/></transition>\n";
            }
            const bool retimed = c.hold > 0 || c.speed != 1.0;
            const long long in = c.kind == ClipKind::Image ? 0 : frames_of(p, c.in);
            o << "                <asset-clip ref=\"" << asset_id[c.path] << "\" name=\"" << xml_escape(c.name)
              << "\" offset=\"" << fcp_time(p, s) << "\" start=\"" << (retimed ? "0s" : fcp_time(p, in))
              << "\" duration=\"" << fcp_time(p, e - s) << "\" srcEnable=\"" << (audio ? "audio" : "video") << "\"";
            if (audio && c.volume != 1.0) {
                o << ">\n";
                o << "                  <adjust-volume amount=\"" << (c.volume > 0 ? 20 * std::log10(c.volume) : -96.0)
                  << "dB\"/>\n";
            } else {
                o << ">\n";
            }
            if (retimed) {
                const long long out = c.hold > 0 ? in : frames_of(p, c.out);
                o << "                  <timeMap>\n";
                o << "                    <timept time=\"0s\" value=\"" << fcp_time(p, in) << "\" interp=\"linear\"/>\n";
                o << "                    <timept time=\"" << fcp_time(p, e - s) << "\" value=\"" << fcp_time(p, out)
                  << "\" interp=\"linear\"/>\n";
                o << "                  </timeMap>\n";
            }
            o << "                </asset-clip>\n";
            at = e;
            last = &c;
        }
        o << "              </spine>\n";
    }
    for (const Marker &m : p.markers)
        o << "              <marker start=\"" << T(m.time) << "\" duration=\"" << fcp_time(p, 1) << "\" value=\""
          << xml_escape(m.name.empty() ? "Marker" : m.name) << "\"/>\n";
    o << "            </gap>\n          </spine>\n        </sequence>\n      </project>\n    </event>\n  </library>\n</fcpxml>\n";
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

}  // namespace

std::string export_otio(const Project &p, const std::string &name) {
    const double rate = p.fps();
    auto F = [&](Micros t) { return double(frames_of(p, t)); };
    std::ostringstream o;
    o << "{\n  \"OTIO_SCHEMA\": \"Timeline.1\",\n  \"name\": \"" << json_escape(name) << "\",\n";
    o << "  \"metadata\": {\"lunduke-video-editor\": {\"width\": " << p.width << ", \"height\": " << p.height << "}},\n";
    o << "  \"global_start_time\": " << rt(0, rate) << ",\n";
    o << "  \"tracks\": {\n    \"OTIO_SCHEMA\": \"Stack.1\", \"name\": \"tracks\", \"metadata\": {}, \"source_range\": null, "
         "\"effects\": [], \"enabled\": true,\n    \"markers\": [";
    bool first = true;
    for (const Marker &m : p.markers) {
        o << (first ? "\n" : ",\n") << "      {\"OTIO_SCHEMA\": \"Marker.2\", \"name\": \""
          << json_escape(m.name.empty() ? "Marker" : m.name) << "\", \"metadata\": {}, \"color\": \"YELLOW\", "
          << "\"marked_range\": " << range(F(m.time), 0, rate) << "}";
        first = false;
    }
    o << "],\n    \"children\": [";
    // Picture tracks bottom first, then sound.
    std::vector<const Track *> order;
    for (const Track &t : p.tracks)
        if (t.picture())
            order.push_back(&t);
    for (const Track &t : p.tracks)
        if (!t.picture())
            order.push_back(&t);
    bool tfirst = true;
    for (const Track *t : order) {
        if (!std::any_of(t->clips.begin(), t->clips.end(), media_clip))
            continue;
        o << (tfirst ? "\n" : ",\n") << "      {\"OTIO_SCHEMA\": \"Track.1\", \"name\": \"" << json_escape(t->name)
          << "\", \"kind\": \"" << (t->kind == TrackKind::Audio ? "Audio" : "Video")
          << "\", \"metadata\": {}, \"source_range\": null, \"effects\": [], \"markers\": [], \"enabled\": " << (t->hidden || t->muted ? "false" : "true")
          << ",\n        \"children\": [";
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
            const double s = F(c.start), e = std::max(s + 1, F(c.end()));
            if (s > at) {
                sep();
                o << "          {\"OTIO_SCHEMA\": \"Gap.1\", \"name\": \"\", \"metadata\": {}, \"effects\": [], \"markers\": [], "
                     "\"enabled\": true, \"source_range\": "
                  << range(0, s - at, rate) << "}";
            } else if (last && c.transition > 0 && p.previous_adjacent(c.id) == last) {
                // Into this clip from the cut on: the outgoing clip runs on
                // past its out point (out_offset), nothing before the cut.
                sep();
                const char *type = c.transition_type == TransitionType::Wipe ? "SMPTE_Wipe" : "SMPTE_Dissolve";
                o << "          {\"OTIO_SCHEMA\": \"Transition.1\", \"name\": \"" << transition_name(c.transition_type)
                  << "\", \"metadata\": {}, \"transition_type\": \"" << type << "\", \"in_offset\": " << rt(0, rate)
                  << ", \"out_offset\": " << rt(std::max(1.0, F(c.transition)), rate) << "}";
            }
            sep();
            const double in = c.kind == ClipKind::Image ? 0 : F(c.in);
            const MediaItem *m = p.media_item(c.path);
            const double avail = m && m->duration > 0 ? F(m->duration) : (c.source_length > 0 ? F(c.source_length) : 0);
            o << "          {\"OTIO_SCHEMA\": \"Clip.1\", \"name\": \"" << json_escape(c.name)
              << "\", \"metadata\": {}, \"enabled\": true, \"markers\": [], \"source_range\": " << range(in, e - s, rate)
              << ",\n           \"media_reference\": {\"OTIO_SCHEMA\": \"ExternalReference.1\", \"name\": \""
              << json_escape(basename_of(c.path)) << "\", \"metadata\": {}, \"available_range\": "
              << (avail > 0 ? range(0, avail, rate) : std::string("null")) << ", \"target_url\": \""
              << json_escape(file_url(c.path)) << "\"},\n           \"effects\": [";
            if (c.hold > 0)
                o << "{\"OTIO_SCHEMA\": \"FreezeFrame.1\", \"name\": \"\", \"effect_name\": \"FreezeFrame\", \"metadata\": {}, "
                     "\"time_scalar\": 0.0}";
            else if (c.speed != 1.0)
                o << "{\"OTIO_SCHEMA\": \"LinearTimeWarp.1\", \"name\": \"\", \"effect_name\": \"LinearTimeWarp\", \"metadata\": {}, "
                     "\"time_scalar\": "
                  << c.speed << "}";
            o << "]}";
            at = e;
            last = &c;
        }
        o << "\n        ]}";
    }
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

bool import_edl(Project &p, const std::string &text, const std::string &edl_dir, EdlReport &rep) {
    rep = EdlReport{};
    const int rate = nominal_rate(p);
    bool drop = false;
    std::vector<Event> ev;
    static const std::regex event_re(
        R"(^\s*(\d+)\s+(\S+)\s+(\S+)\s+(C|D|W\d+|K[BO]?)\s+(?:(\d+)\s+)?(\d\d[:;]\d\d[:;]\d\d[:;.,]\d\d)\s+(\d\d[:;]\d\d[:;]\d\d[:;.,]\d\d)\s+(\d\d[:;]\d\d[:;]\d\d[:;.,]\d\d)\s+(\d\d[:;]\d\d[:;]\d\d[:;.,]\d\d)\s*$)");
    static const std::regex m2_re(R"(^\s*M2\s+(\S+)\s+(-?[\d.]+)\s+(\d\d[:;]\d\d[:;]\d\d[:;.,]\d\d)\s*$)");
    std::istringstream in(text);
    std::string line;
    bool any_line = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::smatch m;
        if (line.rfind("FCM:", 0) == 0) {
            drop = line.find("NON") == std::string::npos && line.find("DROP") != std::string::npos;
            continue;
        }
        if (std::regex_match(line, m, event_re)) {
            any_line = true;
            Event e;
            e.num = std::stoi(m[1]);
            e.reel = m[2];
            e.channel = m[3];
            e.kind = m[4];
            e.len = m[5].matched ? std::stoll(m[5]) : 0;
            e.sin = tc_to_frames(m[6], rate, drop);
            e.sout = tc_to_frames(m[7], rate, drop);
            e.rin = tc_to_frames(m[8], rate, drop);
            e.rout = tc_to_frames(m[9], rate, drop);
            ev.push_back(e);
            continue;
        }
        if (std::regex_match(line, m, m2_re)) {
            for (auto it = ev.rbegin(); it != ev.rend(); ++it)
                if (it->reel == m[1].str()) {
                    it->m2 = std::stod(m[2]);
                    break;
                }
            continue;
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
}

}  // namespace lve
