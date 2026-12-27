// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The timeline model. Plain data plus the edit operations, no GTK and no
// FFmpeg, so it can be tested on its own.
//
// Times are microseconds (int64_t). A clip plays source time [in, out) at
// timeline time [start, start + (out - in) / speed). A freeze frame (hold > 0)
// shows source time `in` for `hold` microseconds.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace lve {

using Micros = std::int64_t;
constexpr Micros kSecond = 1000000;

enum class TrackKind { Video, Overlay, Audio };
// Adjust: an adjustment layer (PW2) on an overlay track; it has no picture
// of its own and applies its grade to everything under it while it lasts.
enum class ClipKind { Media, Image, Text, Adjust };

// Where a picture goes in the project frame. x and y are the top-left corner
// in project pixels; scale is relative to the project width for a media clip
// that is not full-frame, and to the image's own size for an image or text.
struct Transform {
    double x = 0.0;
    double y = 0.0;
    double scale = 1.0;
    double opacity = 1.0;
    double rotation = 0.0;  // degrees, clockwise
};

enum class TextAnim { None = 0, Fade = 1, SlideUp = 2, Roll = 3, Crawl = 4 };

// How a clip starts when it has a transition from the clip before it on the
// same track (Clip::transition > 0). The sound always crossfades.
enum class TransitionType {
    Crossfade = 0,  // dissolve: the incoming clip fades in over the outgoing one
    DipBlack = 1,   // the outgoing clip fades to black, then the incoming fades up
    DipWhite = 2,   // the same through white
    Wipe = 3,       // a soft edge sweeps left to right, revealing the incoming clip
    Slide = 4,      // the incoming clip slides in from the right over the outgoing one
};
constexpr int kTransitionTypes = 5;
// "Crossfade", "Dip to black", ... (UI) and "crossfade", "dip-black", ... (files).
const char *transition_name(TransitionType t);
const char *transition_key(TransitionType t);
bool transition_from_key(const std::string &key, TransitionType &out);

struct TextStyle {
    // The first line is the title (bold); further lines are the subtitle,
    // drawn smaller.
    std::string text;
    std::string font = "Sans";  // family, from the ISO's fonts
    double size = 44;           // points at project size
    bool bold = true;
    bool italic = false;
    int align = 0;  // 0 left, 1 centre, 2 right
    std::uint32_t color = 0xffffffff;  // ARGB
    std::uint32_t outline = 0xff000000;
    double outline_width = 0;  // project pixels, 0 = none
    bool shadow = true;
    bool box = true;
    std::uint32_t box_color = 0xb4141a24;
    std::uint32_t accent = 0xff4caf50;  // bar on the left edge; 0 = none
    int padding = 18;
    TextAnim anim_in = TextAnim::Fade;
    TextAnim anim_out = TextAnim::Fade;
    // even_lines is set for captions (every line the same size, no title
    // line). wrap is the layout width in project pixels (0 = none / default
    // title wrap at render time) and is saved with the clip.
    bool even_lines = false;
    int wrap = 0;
};

// The look new caption tracks start with.
TextStyle default_caption_style();

// A filter on a clip. `type` is a key from effects.hpp; parameters missing
// from `params` take the effect's default.
struct Effect {
    std::string type;
    bool enabled = true;
    std::map<std::string, double> params;
    bool operator==(const Effect &o) const { return type == o.type && enabled == o.enabled && params == o.params; }
};

// A keyframe: a value at a point in the clip's own source time, so trims,
// splits and speed changes keep keys on the same moment of the footage.
struct Key {
    Micros t = 0;
    double v = 0;
    bool operator==(const Key &o) const { return t == o.t && v == o.v; }
};

// Keyframed properties: "opacity" (0..1), "x" and "y" (offset in project
// pixels from where the clip rests), "scale" (zoom around the centre, 1 =
// as placed) and "volume" (gain, 1 = 100 %). Values between keys are
// linear; before the first and after the last they hold.
const std::vector<std::string> &key_properties();

// "Interpret footage as..." (FW2): per-clip overrides for files whose tags
// are wrong or missing. 0 everywhere = believe the file.
struct Interpret {
    // 0 auto, 1 BT.709, 2 BT.601, 3 BT.2020, 4 BT.2020 PQ (HDR), 5 BT.2020 HLG (HDR)
    int space = 0;
    int range = 0;    // 0 auto, 1 limited, 2 full
    double fps = 0;   // 0 = the file's rate; else play the frames at this rate
    // 0 auto (the file's field order), 1 progressive, 2 top field first,
    // 3 bottom field first (2 and 3 are deinterlaced with bwdif), 4 telecined
    // 3:2 (inverse telecine: fieldmatch + decimate back to the film frames).
    int field = 0;
    // FW11: a clip whose frame rate is not the film's: 0 nearest frame (drop
    // or repeat), 1 blend neighbouring frames, 2 optical flow (minterpolate,
    // rendered once to a cached ProRes file; blend until it is ready).
    int motion = 0;
    bool any() const { return space || range || fps > 0 || field || motion; }
    bool operator==(const Interpret &o) const {
        return space == o.space && range == o.range && fps == o.fps && field == o.field && motion == o.motion;
    }
};

// A primary colour grade (PW2) and an input LUT (PW1). Applied in
// full-range BT.709 RGB, in this order: LUT (mixed by lut_mix), white
// balance (temperature, tint), lift / gamma / gain (master plus a colour
// wheel each), contrast around a pivot, saturation, curves.
struct Grade {
    std::string lut;        // .cube file, "" = none
    double lut_mix = 1.0;   // 0..1
    // Wheels: [0..2] colour offset as a point in the wheel (x, y in -1..1,
    // [2] unused), [3] master. Lift -0.5..0.5, gamma -1..1, gain -1..1.
    double lift[4] = {0, 0, 0, 0};
    double gamma[4] = {0, 0, 0, 0};
    double gain[4] = {0, 0, 0, 0};
    double temperature = 0;  // -100 (cool) .. 100 (warm)
    double tint = 0;         // -100 (green) .. 100 (magenta)
    double contrast = 1.0;   // 0..2
    double pivot = 0.435;    // 0..1 (mid grey in BT.709 gamma)
    double saturation = 1.0;  // 0..2
    // Curves through (x, y) points, 0..1, sorted by x: master, red, green,
    // blue. Empty = straight.
    std::vector<std::pair<double, double>> curves[4];
    bool enabled = true;
    bool identity() const;    // changes nothing (LUT included)
    bool grade_identity() const;  // the grade part changes nothing
    bool operator==(const Grade &o) const;
    bool operator!=(const Grade &o) const { return !(*this == o); }
};

struct Clip {
    int id = 0;
    ClipKind kind = ClipKind::Media;
    std::string path;  // media or image file; empty for text
    std::string name;
    Micros in = 0;
    Micros out = 0;
    Micros start = 0;
    Micros source_length = 0;  // length of the media file; 0 = no limit (stills)
    int link = 0;  // id of the linked partner (video <-> audio), 0 = none
    int pair = 0;  // the partner it was imported with, kept after unlink (for the offset badge)
    bool fit = true;  // full-frame: scale the source to the project size
    // With fit: cover the whole frame and crop what spills over (no bars)
    // instead of fitting it all inside (bars on the sides or top).
    bool fill = false;
    Transform xf;
    double volume = 1.0;  // audio clips
    double pan = 0.0;     // -1 left .. 0 centre .. +1 right
    TextStyle text;       // text clips
    std::vector<Effect> effects;
    // Transition from the clip before it on the same track (0 = a cut).
    Micros transition = 0;
    TransitionType transition_type = TransitionType::Crossfade;

    // Playback speed (media clips): 0.25 to 4; 1 = normal. Sound keeps its
    // pitch. Linked partners share it.
    double speed = 1.0;
    // A freeze frame: hold the frame at `in` for this long (0 = a normal clip).
    Micros hold = 0;
    // Keyframes per property, sorted by time.
    std::map<std::string, std::vector<Key>> keys;
    Interpret interp;  // FW2
    Grade grade;       // PW1 LUT, PW2 colour grade (media, image and adjustment clips)

    Micros duration() const {
        if (hold > 0)
            return hold;
        if (speed == 1.0)
            return out - in;
        return Micros(std::llround(double(out - in) / speed));
    }
    Micros end() const { return start + duration(); }
    bool covers(Micros t) const { return t >= start && t < end(); }
    // Source time for a timeline time.
    Micros source_time(Micros t) const {
        if (hold > 0)
            return in;
        if (speed == 1.0)
            return in + (t - start);
        return in + Micros(std::llround(double(t - start) * speed));
    }
    // Source length for a timeline length (trims at this speed).
    Micros source_span(Micros timeline) const {
        return speed == 1.0 ? timeline : Micros(std::llround(double(timeline) * speed));
    }
    // Key time for a timeline time (freeze frames run from `in` at 1x).
    Micros key_time(Micros t) const { return hold > 0 ? in + (t - start) : source_time(t); }
    // Timeline time of a key time.
    Micros key_to_timeline(Micros k) const {
        if (hold > 0 || speed == 1.0)
            return start + (k - in);
        return start + Micros(std::llround(double(k - in) / speed));
    }
    bool has_keys(const std::string &prop) const {
        auto it = keys.find(prop);
        return it != keys.end() && !it->second.empty();
    }
    // A position or zoom keyframe: the picture moves.
    bool moves() const {
        if (has_keys("x") || has_keys("y") || has_keys("scale"))
            return true;
        if (kind != ClipKind::Text)
            return false;
        const auto roll = [](TextAnim a) { return a == TextAnim::Roll || a == TextAnim::Crawl; };
        return roll(text.anim_in) || roll(text.anim_out);
    }
    // The value of `prop` at timeline time t; `dflt` with no keys.
    double key_value(const std::string &prop, Micros t, double dflt) const;
    // Set (or replace, within `tolerance`) a key at timeline time t.
    void set_key(const std::string &prop, Micros t, double v, Micros tolerance);
    // Remove the key nearest timeline time t, within `tolerance`.
    bool remove_key(const std::string &prop, Micros t, Micros tolerance);
    // The un-keyed value of a property (what it is with no keys).
    double rest_value(const std::string &prop) const;
    const Effect *effect(const std::string &type) const;
    // Unique keyframe times on the timeline, inside the clip, sorted.
    std::vector<Micros> key_timeline_times() const;
    // Previous / next keyframe on this clip relative to timeline time `now`
    // (more than 1 ms away). -1 if there is none.
    Micros prev_key_time(Micros now) const;
    Micros next_key_time(Micros now) const;
};

struct Track {
    int id = 0;
    TrackKind kind = TrackKind::Video;
    std::string name;
    double volume = 1.0;
    bool muted = false;
    bool solo = false;
    bool locked = false;
    bool hidden = false;
    std::vector<Clip> clips;  // sorted by start, never overlapping
    // A captions track (an overlay track of text clips, one per caption):
    // every caption takes this style and sits centred at the bottom (or top).
    // Sizes in the style are for a 1080-line frame and scale with the project.
    bool captions = false;
    // A LUT on every clip of this (picture) track, after each clip's own
    // grade (PW1). "" = none.
    std::string lut;
    TextStyle caption_style = default_caption_style();
    int caption_place = 0;  // 0 bottom, 1 top
    // Phase 3 ducking: a voice/dialogue track, and a bed that dips under it.
    bool voice = false;
    bool duck = false;
    double duck_amount = 12;     // dB of reduction while voice is active
    double duck_attack = 0.04;   // seconds
    double duck_release = 0.28;  // seconds

    bool picture() const { return kind != TrackKind::Audio; }
};

// One picture layer at a moment in time, bottom to top.
struct Layer {
    const Track *track = nullptr;
    const Clip *clip = nullptr;
    // The clip before a crossfade: drawn under the incoming clip, past its
    // own out point.
    bool outgoing = false;
};

// Per-frame state of a layer that changes without a new filter graph.
struct LayerState {
    double alpha = 1.0;  // opacity * fades * crossfade * text animation
    double dx = 0, dy = 0;  // project pixels (text slide animation, slide transition)
    // Wipe transition: the fraction of the picture shown, from the left edge
    // (1 = all of it). The edge is soft.
    double wipe = 1.0;
};

// Clips copied for the clipboard (copy, cut, paste, duplicate), each with
// the track it came from.
struct ClipBundle {
    struct Item {
        int track = 0;  // source track id
        TrackKind kind = TrackKind::Video;
        Clip clip;
    };
    std::vector<Item> items;
    Micros origin = 0;  // the earliest start
    Micros end = 0;     // the latest end
    bool empty() const { return items.empty(); }
};

struct Marker {
    Micros time = 0;
    std::string name;
};

// FW8: a sequence not being edited right now. The one being edited lives
// in Project::tracks and Project::markers.
struct Sequence {
    int id = 0;
    std::string name;
    std::vector<Track> tracks;
    std::vector<Marker> markers;
    Micros in_point = -1, out_point = -1;
};

// A clip of another sequence (nesting) is a media clip whose path is
// "sequence:<id>": trims, speed, links and keyframes work as for any clip.
inline bool is_sequence_path(const std::string &path) { return path.rfind("sequence:", 0) == 0; }
inline int sequence_of(const std::string &path) {
    return is_sequence_path(path) ? std::atoi(path.c_str() + 9) : 0;
}
inline std::string sequence_path(int id) { return "sequence:" + std::to_string(id); }

enum class MediaType { Video, Audio, Image };

// A file in the media bin.
struct MediaItem {
    std::string path;
    std::string name;
    MediaType type = MediaType::Video;
    Micros duration = 0;
    int width = 0, height = 0;
    bool has_audio = false;
    bool has_video = false;
    double fps = 0;
    std::string codecs;  // "H.264 + AAC"
    bool pending = false;  // probe still running; saved as a path so a Save cannot drop it
    int folder = 0;        // MediaFolder id, 0 = the bin root
    int label = 0;         // 0 none, 1..7 colour labels
    bool favorite = false;
    Micros added = 0;      // when it entered the bin (unix microseconds)
};

// A folder in the media bin. parent 0 = the bin root.
struct MediaFolder {
    int id = 0;
    std::string name;
    int parent = 0;
};

class Project {
public:
    Project() { touch(); }
    static constexpr int kMaxVideoTracks = 4;
    static constexpr int kMaxAudioTracks = 4;
    static constexpr int kMaxOverlayTracks = 4;

    int width = 1920;
    int height = 1080;
    int fps_num = 30;
    int fps_den = 1;
    int sample_rate = 48000;
    // Colour precision of the working space (FW4): 8 or 10 bits. 10 keeps
    // gradients and grades smooth for 10-bit masters; the preview uses it
    // at Full quality, export always (and 10-bit export formats force it).
    int precision = 8;
    // A LUT on the whole picture, last (PW1): a show look or a display
    // transform. Preview and export both use it. "" = none.
    std::string output_lut;
    // Picture tracks are drawn in vector order: the first is the bottom.
    std::vector<Track> tracks;
    std::vector<Marker> markers;  // sorted by time
    std::vector<MediaItem> media;
    std::vector<MediaFolder> folders;
    Micros in_point = -1;   // export range, -1 = not set
    Micros out_point = -1;
    // FW8: the sequence being edited (tracks, markers and range above) and
    // the others. Clip ids are unique across all of them.
    int sequence_id = 1;
    std::string sequence_name = "Sequence 1";
    std::vector<Sequence> sequences;

    // A new empty sequence (Video 1 and Audio 1); returns its id. Not opened.
    int new_sequence(const std::string &name);
    // A copy of a sequence (the open one or a stored one), with new clip
    // and track ids; returns its id.
    int duplicate_sequence(int id, const std::string &name);
    // Open another sequence for editing; the current one is stored.
    bool open_sequence(int id);
    bool rename_sequence(int id, const std::string &name);
    // Remove a stored sequence that no other sequence uses as a clip.
    bool delete_sequence(int id);
    bool sequence_used(int id) const;
    // Every sequence id, the open one included, in order of id.
    std::vector<int> sequence_ids() const;
    std::string sequence_title(int id) const;
    Micros sequence_duration(int id) const;
    // The project with sequence `id` open (for rendering a nested clip).
    Project with_sequence_open(int id) const;
    // Does sequence `outer` contain `inner` (directly or deeper)? Nesting
    // inner into outer is refused when inner contains outer.
    bool sequence_contains(int outer, int inner) const;
    // A clip that plays sequence `id` (picture and/or linked sound), put
    // in at `at` with an insert edit. 0, changing nothing, on failure or
    // when that would nest a sequence in itself.
    int nest_sequence(int id, int vtrack, int atrack, Micros at);
    // Move the selected clips into a new sequence and put one nested clip
    // in their place. Returns the new sequence id, or 0.
    int nest_clips(const std::vector<int> &ids, const std::string &name);

    int add_track(TrackKind kind, const std::string &name);
    // Removes an empty track. Returns false if it has clips.
    bool remove_track(int track_id);
    int count_tracks(TrackKind kind) const;
    // Adds a clip; returns its id, or 0 if it would overlap another clip or
    // the track is locked.
    int add_clip(int track_id, Clip clip);

    Track *track(int track_id);
    const Track *track(int track_id) const;
    Clip *clip(int clip_id);
    const Clip *clip(int clip_id) const;
    Track *track_of(int clip_id);
    const Track *track_of(int clip_id) const;
    bool editable(int clip_id) const;  // exists and its track is unlocked

    // Link a video clip and an audio clip so moves and trims apply to both.
    bool link(int a, int b);
    // Break the link. Afterwards each clip moves and trims on its own.
    void unlink(int clip_id);
    // Unlink and move the audio partner of a video clip to a new audio track
    // (or the first free one). Returns the audio clip id, or 0.
    int detach_audio(int clip_id);

    // Move a clip by delta (and its linked partner, if with_link). Fails,
    // changing nothing, if anything would overlap or start before 0.
    bool move(int clip_id, Micros delta, bool with_link = true);
    // Move to another track of the same kind, at a new start. The linked
    // partner moves by the same time delta but stays on its track.
    bool move_to(int clip_id, int track_id, Micros new_start, bool with_link = true);
    // Change a clip's in point (start moves with it so the out edge stays
    // put on the timeline). Linked partner trims by the same amount.
    bool trim_in(int clip_id, Micros new_in, bool with_link = true);
    // With ripple, later clips on the same tracks move by the change.
    bool trim_out(int clip_id, Micros new_out, bool with_link = true, bool ripple = false);
    // Split at timeline time t. The right half gets a new id; linked pairs
    // split together and the right halves are linked to each other.
    // Returns the new id of the right half of clip_id, or 0.
    int split(int clip_id, Micros t, bool with_link = true);
    // Split every clip under t on unlocked tracks. Returns how many split.
    int split_all(Micros t);
    // Remove a clip (and its partner if with_link). With ripple, the gap
    // closes: later clips on the same tracks (and their partners) move left.
    // Returns false if nothing was removed. `rippled` says if the gap closed.
    bool remove(int clip_id, bool with_link = true, bool ripple = false, bool *rippled = nullptr);
    // Empty space on a track at `at`: between two clips, or from the start
    // of the track to the first clip. False if `at` is on a clip or after
    // the last clip (trailing space is not a gap).
    bool gap_at(int track_id, Micros at, Micros *gap_start, Micros *gap_end) const;
    // Close the gap under `at` on `track_id`: later clips on that track
    // (and linked partners if with_link) move left by the gap length.
    // Markers after the gap move with them. False, changing nothing, if
    // there is no gap or a clip would overlap (linked partners stay in sync).
    bool close_gap(int track_id, Micros at, bool with_link = true);
    // Move every keyframe at timeline time `from` to `to`, clamped inside
    // the clip. Keys of the same property already at `to` are replaced.
    bool move_keys_at(int clip_id, Micros from, Micros to);
    // Add a keyframe at timeline time t. Properties that already have keys
    // get one at the current interpolated value; a clip with no keys gets
    // opacity (picture) or volume (audio).
    bool add_keys_at(int clip_id, Micros t);
    // Remove every keyframe at timeline time t (within half a frame).
    bool remove_keys_at(int clip_id, Micros t);
    // Change a clip's speed (and its linked partner's). The clip gets longer
    // or shorter from its start; later clips on the same tracks (and their
    // partners) move to make room or close up. False, changing nothing, if
    // that would make anything overlap.
    bool set_speed(int clip_id, double speed, bool with_link = true);
    // Interpret a clip's frames as running at `fps` (FW2): a 60 fps file
    // read as 24 fps plays in slow motion, frame for frame. `file_fps` is
    // the file's own rate; fps 0 goes back to the file's rate. Linked
    // partners follow (through set_speed). False if the result is outside
    // the speed limits or would overlap.
    bool interpret_rate(int clip_id, double fps, double file_fps);
    static constexpr double kMaxClipVolume = 4.0;  // +12 dB
    static constexpr double kMinSpeed = 0.25, kMaxSpeed = 4.0;
    // Freeze frame: split the clip under t (and its linked partner) and put a
    // still of that frame, `length` long, between the halves; everything
    // after on those tracks moves right. Returns the freeze clip id, or 0.
    int freeze_frame(int clip_id, Micros t, Micros length);
    // Crossfade length into this clip from the one before it (0 removes).
    // Clamped to the shorter of the two clips; applied to the linked partner
    // too. Returns the length set, or -1 if there is no clip right before.
    Micros set_transition(int clip_id, Micros length);
    // The clip right before this one on its track, ending where it starts
    // (within one frame), or nullptr.
    const Clip *previous_adjacent(int clip_id) const;
    // The clip right after this one, starting where it ends, or nullptr.
    const Clip *next_adjacent(int clip_id) const;

    // FW7 trim edits. All or nothing: false, changing nothing, if a clip
    // would run out of media, get shorter than a frame, or overlap.
    // Roll: move the cut at the end of `clip_id` (into the clip right after
    // it) by `delta`; the two clips change length, nothing else moves.
    bool roll(int clip_id, Micros delta, bool with_link = true);
    // Slip: show a later (delta > 0) or earlier part of the media in the
    // same place and length. delta is in source time. Keyframes stay where
    // they are on the timeline.
    bool slip(int clip_id, Micros delta, bool with_link = true);
    // Slide: move the clip along the timeline between its neighbours, which
    // get longer or shorter to keep the cuts closed; its own content and
    // length stay the same.
    bool slide(int clip_id, Micros delta, bool with_link = true);

    // FW6 three-point editing. Put `src` (in, out, speed and the rest set;
    // its start is ignored) at `at`: the picture on `vtrack` and a linked
    // sound copy on `atrack` (either may be 0). Insert: clips under `at` on
    // those tracks are split (with their partners) and everything from `at`
    // on, on every unlocked track, moves right by the clip's length, markers
    // too. Overwrite: whatever is in [at, at + length) on those two tracks is
    // cut out; nothing else moves. Returns the new picture (else sound)
    // clip id; 0, changing nothing, on failure.
    int three_point(const Clip &src, int vtrack, int atrack, Micros at, bool overwrite);
    // Replace a clip's media, keeping its place, length, effects, grade and
    // keyframes; the new media plays from `src_in`. A linked sound partner
    // follows when the new file has sound (else it is unlinked and left).
    // False, changing nothing, if the new media is too short.
    bool replace_media(int clip_id, const MediaItem &m, Micros src_in);

    // Several clips at once (multi-select). All or nothing: on failure the
    // project is unchanged.
    bool move_many(const std::vector<int> &ids, Micros delta, bool with_link = true);
    // Removes every clip (and partners if with_link). With ripple, each gap
    // closes, latest first. Returns how many were removed.
    int remove_many(const std::vector<int> &ids, bool with_link = true, bool ripple = false);
    // Copy clips (with linked partners if with_link), effects and all.
    ClipBundle copy_clips(const std::vector<int> &ids, bool with_link = true) const;
    // Paste a copy with its earliest clip at `at`. Each source track's clips
    // go back on that track when there is room, else on another unlocked
    // track of the same kind, else on a new track. Links inside the copy are
    // kept. Returns the new clip ids (empty, and nothing changed, on failure).
    std::vector<int> paste(const ClipBundle &bundle, Micros at);
    // "Video 3", "Titles 2", "Audio 2": the next default name for a kind.
    std::string default_track_name(TrackKind kind) const;
    int max_tracks(TrackKind kind) const {
        return kind == TrackKind::Audio ? kMaxAudioTracks : kind == TrackKind::Overlay ? kMaxOverlayTracks : kMaxVideoTracks;
    }
    // Adds a track of a kind where it belongs (video under overlays), or 0
    // if there are already as many as allowed.
    int add_track_sorted(TrackKind kind, const std::string &name = "");

    // Free space for a clip of length `dur` at `start` on a track.
    bool is_free(int track_id, Micros start, Micros dur, int ignore_id = 0) const;
    // Edges, markers and the range: what a dragged edge snaps to.
    std::vector<Micros> snap_points(const std::vector<int> &exclude) const;

    void add_marker(Micros t, const std::string &name = "");
    bool remove_marker_near(Micros t, Micros tolerance);

    // Bin.
    const MediaItem *media_item(const std::string &path) const;
    void add_media(const MediaItem &item);  // replaces an item with the same path
    bool remove_media(const std::string &path);  // only when unused
    bool media_used(const std::string &path) const;
    // Point every clip and bin item that uses `from` at `item.path` (a
    // moved or renamed file). Walks the open sequence and every stored
    // sequence. The bin entry takes the new file's details; clips keep
    // their trims. Returns how many clips changed.
    int relink(const std::string &from, const MediaItem &item);
    // Media paths (bin and clips) that are not on this computer.
    std::vector<std::string> missing_media() const;
    MediaItem *media_item_mut(const std::string &path);
    int add_folder(const std::string &name, int parent = 0);
    bool rename_folder(int id, const std::string &name);
    bool delete_folder(int id);  // items and child folders move to the parent
    bool move_media_to_folder(const std::string &path, int folder);
    bool set_media_label(const std::string &path, int label);
    bool set_media_favorite(const std::string &path, bool on);
    const MediaFolder *folder(int id) const;

    Micros duration() const;
    double fps() const { return double(fps_num) / fps_den; }
    Micros frame_time(std::int64_t frame) const { return frame * kSecond * fps_den / fps_num; }
    // +1 us: frame_time truncates, so frame_at(frame_time(f)) == f.
    std::int64_t frame_at(Micros t) const { return (t + 1) * fps_num / (kSecond * fps_den); }
    // Snap a time to the frame grid (round down).
    Micros frame_floor(Micros t) const { return frame_time(frame_at(t)); }

    // Visible picture layers at t, bottom to top (Video and Overlay tracks).
    std::vector<Layer> layers_at(Micros t) const;
    LayerState layer_state(const Layer &layer, Micros t) const;
    // Progress 0..1 through the transition into this clip at t, or -1 when t
    // is not inside one (or the clip has no transition or nothing before it).
    double transition_progress(const Clip &clip, Micros t) const;
    // How far before the cut a transition starts. Normally 0: the outgoing
    // clip plays on past its out point under the incoming one. When the
    // outgoing clip has no media left after its out point (trimmed to the
    // end of its file) but the incoming one has media before its in point,
    // the transition is played before the cut instead (both clips keep
    // moving; no frozen picture, no silence). Otherwise 0, and the
    // outgoing picture holds its last frame while its sound fades out
    // where its media ends.
    Micros transition_lead(const Clip &incoming) const;
    // Media time the outgoing clip still has after its out point (-1 = no
    // limit: stills, titles, unknown length).
    static Micros tail_media(const Clip &c);
    // A dip transition draws a solid layer between the outgoing and incoming
    // clips. Its opacity at t (0 outside a dip), and its colour (0xRRGGBB).
    double dip_alpha(const Clip &incoming, Micros t) const;
    static std::uint32_t dip_color(TransitionType t) { return t == TransitionType::DipWhite ? 0xffffffu : 0x000000u; }
    // Whether a clip's opacity can change over time or is below 1 (it then
    // needs an alpha channel in the filter graph).
    bool needs_alpha(const Clip &clip) const;
    // Audio: is this track heard (mute and solo)?
    bool audible(const Track &track) const;

    // Copy scalars, media, markers and sequence shells; leave tracks alone.
    void copy_meta_from(const Project &src);
    // Bumped by every edit, so caches know to rebuild.
    std::uint64_t revision() const { return revision_; }
    // Revisions come from one process-wide counter, so a project restored by
    // undo never reuses a number a cache has seen for other content.
    void touch();
    // Put back a revision after a transient change that is not an edit, such
    // as rolling back a failed import on a project that was clean.
    void restore_revision(std::uint64_t rev) { revision_ = rev; }
    int next_id() const { return next_id_; }
    void set_next_id(int id) { next_id_ = std::max(next_id_, id); }
    // Check the invariants (sorted, no overlaps, valid links). Empty = good.
    std::string validate() const;
    // Nested clips that were never trimmed follow the inner sequence length.
    void sync_nested_lengths();

private:
    bool fits(const Track &track, const Clip &clip, int ignore_id, int ignore_id2) const;
    // Every clip on these tracks in range, at least a frame long and not
    // overlapping (FW7 edits check their result with it).
    bool trim_valid(const std::set<int> &track_ids) const;
    void sort_track(Track &track);
    int next_id_ = 1;
    std::uint64_t revision_ = 0;
};

// Seconds as "1:02.15" (minutes:seconds.frames) and timecode "00:01:02:15".
std::string format_time(Micros t, double fps);
std::string format_timecode(Micros t, double fps);

}  // namespace lve
