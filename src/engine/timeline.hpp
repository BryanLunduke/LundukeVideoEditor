// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The timeline model. Plain data plus a few edit operations, no GTK and no
// FFmpeg, so it can be tested on its own.
//
// Times are microseconds (int64_t). A clip plays source time [in, out) at
// timeline time [start, start + (out - in)).

#include <cstdint>
#include <string>
#include <vector>

namespace lve {

using Micros = std::int64_t;
constexpr Micros kSecond = 1000000;

enum class TrackKind { Video, Overlay, Audio };
enum class ClipKind { Media, Image, Text };

// Where a picture goes in the project frame. x and y are the top-left corner
// in project pixels; scale is relative to the source size (or to the project
// size for a full-frame clip, see Clip::fit).
struct Transform {
    double x = 0.0;
    double y = 0.0;
    double scale = 1.0;
    double opacity = 1.0;
};

struct TextStyle {
    std::string text;      // first line, bold
    std::string subtitle;  // optional second line, smaller
    std::string font = "Sans 44";  // Pango description, from the ISO's fonts
    std::uint32_t color = 0xffffffff;   // ARGB
    bool box = true;
    std::uint32_t box_color = 0xb4141a24;
    std::uint32_t accent = 0xff4caf50;  // bar on the left edge; 0 = none
    int padding = 18;
};

struct Clip {
    int id = 0;
    ClipKind kind = ClipKind::Media;
    std::string path;  // media or image file; empty for text
    std::string name;
    Micros in = 0;
    Micros out = 0;
    Micros start = 0;
    int link = 0;      // id of the linked partner (video <-> audio), 0 = none
    bool fit = true;   // full-frame: scale the source to the project size
    Transform xf;
    double volume = 1.0;  // audio clips
    TextStyle text;       // text clips

    Micros duration() const { return out - in; }
    Micros end() const { return start + duration(); }
    bool covers(Micros t) const { return t >= start && t < end(); }
    // Source time for a timeline time.
    Micros source_time(Micros t) const { return in + (t - start); }
};

struct Track {
    int id = 0;
    TrackKind kind = TrackKind::Video;
    std::string name;
    double volume = 1.0;
    bool muted = false;
    bool hidden = false;
    std::vector<Clip> clips;  // sorted by start, never overlapping
};

// One picture layer at a moment in time, bottom to top.
struct Layer {
    const Track *track = nullptr;
    const Clip *clip = nullptr;
};

class Project {
public:
    int width = 1920;
    int height = 1080;
    int fps_num = 30;
    int fps_den = 1;
    int sample_rate = 48000;
    // Picture tracks are drawn in vector order: the first is the bottom.
    std::vector<Track> tracks;

    int add_track(TrackKind kind, const std::string &name);
    // Adds a clip; returns its id, or 0 if it would overlap another clip.
    int add_clip(int track_id, Clip clip);

    Track *track(int track_id);
    const Track *track(int track_id) const;
    Clip *clip(int clip_id);
    const Clip *clip(int clip_id) const;
    Track *track_of(int clip_id);

    // Link a video clip and an audio clip so moves and trims apply to both.
    bool link(int a, int b);
    // Break the link. Afterwards each clip moves and trims on its own.
    void unlink(int clip_id);

    // Move a clip (and its linked partner) by delta. Fails, changing nothing,
    // if either would overlap a neighbour or start before 0.
    bool move(int clip_id, Micros delta);
    // Change a clip's in point (start moves with it so the out edge stays
    // put on the timeline). Linked partner trims by the same amount.
    bool trim_in(int clip_id, Micros new_in);
    bool trim_out(int clip_id, Micros new_out);
    // Split at timeline time t. The right half gets a new id; linked pairs
    // split together and the right halves are linked to each other.
    // Returns the new id of the right half of clip_id, or 0.
    int split(int clip_id, Micros t);

    Micros duration() const;
    double fps() const { return double(fps_num) / fps_den; }
    Micros frame_time(std::int64_t frame) const { return frame * kSecond * fps_den / fps_num; }

    // Visible picture layers at t, bottom to top (Video and Overlay tracks).
    std::vector<Layer> layers_at(Micros t) const;
    // A key that changes whenever the set of layers, or their placement,
    // changes. Used to cache compiled filter graphs per segment.
    std::string layer_key(Micros t) const;

    // Bumped by every edit, so caches know to rebuild.
    std::uint64_t revision() const { return revision_; }
    void touch() { ++revision_; }

private:
    bool fits(const Track &track, const Clip &clip, int ignore_id, int ignore_id2) const;
    void sort_track(Track &track);
    int next_id_ = 1;
    std::uint64_t revision_ = 1;
};

}  // namespace lve
