// SPDX-License-Identifier: GPL-3.0-or-later

#include "captions.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>

namespace lve {

namespace {

// "00:01:02,345" (also a '.' before the milliseconds, and 1 to 3 digits).
bool parse_time(const std::string &s, Micros &out) {
    int h = 0, m = 0, sec = 0, n = 0;
    char sep = 0;
    if (std::sscanf(s.c_str(), " %d:%d:%d%c%n", &h, &m, &sec, &sep, &n) < 4 || (sep != ',' && sep != '.'))
        return false;
    std::size_t i = std::size_t(n);
    Micros frac = 0;
    int digits = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 6) {
        frac = frac * 10 + (s[i] - '0');
        ++digits;
        ++i;
    }
    if (digits == 0 || h < 0 || m < 0 || m > 59 || sec < 0 || sec > 59)
        return false;
    while (digits < 6) {
        frac *= 10;
        ++digits;
    }
    out = ((Micros(h) * 60 + m) * 60 + sec) * kSecond + frac;
    return true;
}

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

// Drop <tags> and {\ass overrides}.
std::string strip_tags(const std::string &s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '<') {
            const std::size_t e = s.find('>', i);
            if (e != std::string::npos && e - i < 64) {
                i = e;
                continue;
            }
        }
        if (s[i] == '{' && i + 1 < s.size() && s[i + 1] == '\\') {
            const std::size_t e = s.find('}', i);
            if (e != std::string::npos) {
                i = e;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

}  // namespace

std::string srt_time(Micros t) {
    t = std::max<Micros>(0, t);
    const Micros ms = (t + 500) / 1000;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld,%03lld", (long long)(ms / 3600000), (long long)(ms / 60000 % 60),
                  (long long)(ms / 1000 % 60), (long long)(ms % 1000));
    return buf;
}

std::vector<Cue> parse_srt(const std::string &input, int *skipped) {
    std::string text = input;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xef && static_cast<unsigned char>(text[1]) == 0xbb &&
        static_cast<unsigned char>(text[2]) == 0xbf)
        text.erase(0, 3);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    std::vector<std::string> lines;
    {
        std::istringstream in(text);
        std::string l;
        while (std::getline(in, l))
            lines.push_back(l);
    }
    std::vector<Cue> cues;
    int bad = 0;
    std::size_t i = 0;
    while (i < lines.size()) {
        // Find the next timing line (the number above it is optional).
        const std::size_t arrow = lines[i].find("-->");
        if (arrow == std::string::npos) {
            ++i;
            continue;
        }
        Cue c;
        const bool ok = parse_time(lines[i].substr(0, arrow), c.start) && parse_time(lines[i].substr(arrow + 3), c.end);
        ++i;
        std::string body;
        while (i < lines.size() && !trim(lines[i]).empty()) {
            // A timing line with no blank line before it starts the next cue.
            if (lines[i].find("-->") != std::string::npos)
                break;
            const std::string t = trim(strip_tags(lines[i]));
            if (!t.empty())
                body += (body.empty() ? "" : "\n") + t;
            ++i;
        }
        // A cue number left at the end of the body belongs to the next cue.
        if (i < lines.size() && lines[i].find("-->") != std::string::npos && !body.empty()) {
            const auto nl = body.rfind('\n');
            const std::string last = nl == std::string::npos ? body : body.substr(nl + 1);
            if (!last.empty() && std::all_of(last.begin(), last.end(), [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)); }))
                body = nl == std::string::npos ? std::string() : body.substr(0, nl);
        }
        if (!ok || c.end <= c.start || body.empty()) {
            ++bad;
            continue;
        }
        c.text = body;
        cues.push_back(c);
    }
    std::stable_sort(cues.begin(), cues.end(), [](const Cue &a, const Cue &b) { return a.start < b.start; });
    if (skipped)
        *skipped = bad;
    return cues;
}

std::string vtt_time(Micros t) {
    t = std::max<Micros>(0, t);
    const Micros ms = (t + 500) / 1000;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld.%03lld", (long long)(ms / 3600000), (long long)(ms / 60000 % 60),
                  (long long)(ms / 1000 % 60), (long long)(ms % 1000));
    return buf;
}

std::vector<Cue> parse_vtt(const std::string &input, int *skipped) {
    std::string text = input;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xef && static_cast<unsigned char>(text[1]) == 0xbb &&
        static_cast<unsigned char>(text[2]) == 0xbf)
        text.erase(0, 3);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    // Hours are optional in WebVTT: turn MM:SS.mmm into 00:MM:SS.mmm so the
    // SubRip reader can take it, and '.' into ','.
    std::string srt;
    std::istringstream in(text);
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (header) {
            const std::string t = trim(line);
            if (t.rfind("WEBVTT", 0) == 0 || t.rfind("NOTE", 0) == 0 || t.empty())
                continue;
            header = false;
        }
        const auto arrow = line.find("-->");
        if (arrow != std::string::npos) {
            auto stamp = [](std::string s) {
                s = trim(s);
                const auto sp = s.find(' ');
                if (sp != std::string::npos)
                    s = s.substr(0, sp);
                for (char &c : s)
                    if (c == '.')
                        c = ',';
                int colons = 0;
                for (char c : s)
                    colons += c == ':';
                if (colons == 1)
                    s = "00:" + s;
                return s;
            };
            line = stamp(line.substr(0, arrow)) + " --> " + stamp(line.substr(arrow + 3));
        }
        srt += line + "\n";
    }
    return parse_srt(srt, skipped);
}

std::string write_vtt(const std::vector<Cue> &cues) {
    std::string out = "WEBVTT\n\n";
    int n = 1;
    for (const Cue &c : cues) {
        out += std::to_string(n++) + "\n" + vtt_time(c.start) + " --> " + vtt_time(c.end) + "\n" + c.text + "\n\n";
    }
    return out;
}

std::vector<Cue> parse_captions(const std::string &text, const std::string &path, int *skipped) {
    std::string lower = path;
    for (char &c : lower)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    std::string head = text.substr(0, std::min<std::size_t>(text.size(), 16));
    if (head.size() >= 3 && static_cast<unsigned char>(head[0]) == 0xef)
        head = text.substr(3, std::min<std::size_t>(text.size() - 3, 16));
    const bool vtt = (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".vtt") == 0) ||
                     head.rfind("WEBVTT", 0) == 0;
    return vtt ? parse_vtt(text, skipped) : parse_srt(text, skipped);
}

std::string write_srt(const std::vector<Cue> &cues) {
    std::string out;
    int n = 1;
    for (const Cue &c : cues) {
        out += std::to_string(n++) + "\n" + srt_time(c.start) + " --> " + srt_time(c.end) + "\n" + c.text + "\n\n";
    }
    return out;
}

int caption_track(const Project &p) {
    for (const auto &t : p.tracks)
        if (t.captions)
            return t.id;
    return 0;
}

Clip make_caption(const std::string &text, Micros start, Micros length) {
    Clip c;
    c.kind = ClipKind::Text;
    c.name = text.substr(0, text.find('\n'));
    if (c.name.size() > 40)
        c.name = c.name.substr(0, 40) + "\u2026";
    c.text = default_caption_style();
    c.text.text = text;
    c.in = 0;
    c.out = std::max<Micros>(1000, length);
    c.start = start;
    c.fit = false;
    return c;
}

int import_captions(Project &p, const std::vector<Cue> &cues, Micros offset) {
    int tid = caption_track(p);
    if (!tid) {
        if (p.count_tracks(TrackKind::Overlay) >= Project::kMaxOverlayTracks)
            return -1;
        tid = p.add_track_sorted(TrackKind::Overlay, "Captions");
        if (!tid)
            return -1;
        p.track(tid)->captions = true;
    }
    const Micros frame = p.frame_time(1);
    int n = 0;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        Micros start = p.frame_floor(cues[i].start + offset + frame / 2);
        Micros end = p.frame_floor(cues[i].end + offset + frame / 2);
        if (i + 1 < cues.size())
            end = std::min(end, p.frame_floor(cues[i + 1].start + offset + frame / 2));
        start = std::max<Micros>(0, start);
        if (end - start < frame)
            continue;
        // Keep clear of captions already on the track.
        const Track *t = p.track(tid);
        bool clash = false;
        for (const auto &k : t->clips)
            if (k.start < end && start < k.end()) {
                if (k.start <= start) {
                    start = k.end();
                } else {
                    end = k.start;
                }
                clash = end - start < frame;
                if (clash)
                    break;
            }
        if (clash)
            continue;
        if (p.add_clip(tid, make_caption(cues[i].text, start, end - start)))
            ++n;
    }
    p.touch();
    return n;
}

std::vector<Cue> caption_cues(const Project &p, int track_id) {
    if (!track_id)
        track_id = caption_track(p);
    std::vector<Cue> out;
    const Track *t = p.track(track_id);
    if (!t)
        return out;
    for (const auto &c : t->clips)
        if (c.kind == ClipKind::Text && !c.text.text.empty())
            out.push_back({c.start, c.end(), c.text.text});
    return out;
}

}  // namespace lve
