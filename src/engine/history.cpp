// SPDX-License-Identifier: GPL-3.0-or-later

#include "history.hpp"

#include <map>

namespace lve {

namespace {

std::size_t str_bytes(const std::string &s) { return s.capacity() > 15 ? s.capacity() + 1 : 0; }

std::size_t clip_bytes(const Clip &c) {
    std::size_t n = sizeof(Clip) + str_bytes(c.path) + str_bytes(c.name) + str_bytes(c.text.text) +
                    str_bytes(c.text.font) + str_bytes(c.grade.lut);
    for (const auto &e : c.effects)
        n += sizeof(Effect) + str_bytes(e.type) + e.params.size() * 64;
    for (const auto &k : c.keys)
        n += 64 + str_bytes(k.first) + k.second.capacity() * sizeof(Key);
    for (const auto &cv : c.grade.curves)
        n += cv.capacity() * sizeof(cv[0]);
    return n;
}

std::size_t track_bytes(const Track &t) {
    std::size_t n = sizeof(Track) + str_bytes(t.name) + (t.clips.capacity() - t.clips.size()) * sizeof(Clip);
    for (const auto &c : t.clips)
        n += clip_bytes(c);
    return n;
}

std::size_t tracks_bytes(const std::vector<Track> &tracks) {
    std::size_t n = tracks.capacity() * sizeof(Track);
    for (const auto &t : tracks)
        n += track_bytes(t);
    return n;
}

std::size_t markers_bytes(const std::vector<Marker> &m) {
    std::size_t n = m.capacity() * sizeof(Marker);
    for (const auto &k : m)
        n += str_bytes(k.name);
    return n;
}

bool text_equal(const TextStyle &a, const TextStyle &b) {
    return a.text == b.text && a.font == b.font && a.size == b.size && a.bold == b.bold && a.italic == b.italic &&
           a.align == b.align && a.color == b.color && a.outline == b.outline && a.outline_width == b.outline_width &&
           a.shadow == b.shadow && a.box == b.box && a.box_color == b.box_color && a.accent == b.accent &&
           a.padding == b.padding && a.anim_in == b.anim_in && a.anim_out == b.anim_out && a.even_lines == b.even_lines &&
           a.wrap == b.wrap;
}

bool clip_equal(const Clip &a, const Clip &b) {
    return a.id == b.id && a.kind == b.kind && a.path == b.path && a.name == b.name && a.in == b.in && a.out == b.out &&
           a.start == b.start && a.source_length == b.source_length && a.link == b.link && a.pair == b.pair &&
           a.fit == b.fit && a.fill == b.fill && a.xf.x == b.xf.x && a.xf.y == b.xf.y && a.xf.scale == b.xf.scale &&
           a.xf.opacity == b.xf.opacity && a.xf.rotation == b.xf.rotation && a.volume == b.volume && a.pan == b.pan &&
           text_equal(a.text, b.text) && a.effects == b.effects && a.transition == b.transition &&
           a.transition_type == b.transition_type && a.speed == b.speed && a.hold == b.hold && a.keys == b.keys &&
           a.interp == b.interp && a.grade == b.grade;
}

bool track_equal(const Track &a, const Track &b) {
    if (a.id != b.id || a.kind != b.kind || a.name != b.name || a.volume != b.volume || a.muted != b.muted ||
        a.solo != b.solo || a.locked != b.locked || a.hidden != b.hidden || a.captions != b.captions || a.lut != b.lut ||
        a.caption_place != b.caption_place || !text_equal(a.caption_style, b.caption_style) || a.voice != b.voice ||
        a.duck != b.duck || a.duck_amount != b.duck_amount || a.duck_attack != b.duck_attack ||
        a.duck_release != b.duck_release || a.clips.size() != b.clips.size())
        return false;
    for (std::size_t i = 0; i < a.clips.size(); ++i)
        if (!clip_equal(a.clips[i], b.clips[i]))
            return false;
    return true;
}

std::shared_ptr<Track> share_track(const Track &t, const std::vector<std::shared_ptr<Track>> *prev) {
    if (prev) {
        for (const auto &p : *prev)
            if (p && p->id == t.id && track_equal(*p, t))
                return p;
    }
    return std::make_shared<Track>(t);
}

}  // namespace

std::size_t approx_bytes(const Project &p) {
    std::size_t n = sizeof(Project) + tracks_bytes(p.tracks) + markers_bytes(p.markers);
    n += p.media.capacity() * sizeof(MediaItem);
    for (const auto &m : p.media)
        n += str_bytes(m.path) + str_bytes(m.name) + str_bytes(m.codecs);
    for (const auto &s : p.sequences)
        n += sizeof(Sequence) + str_bytes(s.name) + tracks_bytes(s.tracks) + markers_bytes(s.markers);
    return n;
}

History::TrackSnap History::snapshot_tracks(const Project &p) { return snapshot_tracks(p, nullptr); }

History::TrackSnap History::snapshot_tracks(const Project &p, const TrackSnap *share_with) {
    TrackSnap s;
    s.shell = p;
    s.shell.tracks.clear();
    for (auto &seq : s.shell.sequences)
        seq.tracks.clear();
    const auto *prev = share_with ? &share_with->tracks : nullptr;
    for (const auto &t : p.tracks)
        s.tracks.push_back(share_track(t, prev));
    for (std::size_t i = 0; i < p.sequences.size(); ++i) {
        const auto *prev_seq =
            share_with && i < share_with->sequence_tracks.size() ? &share_with->sequence_tracks[i] : nullptr;
        std::vector<std::shared_ptr<Track>> st;
        for (const auto &t : p.sequences[i].tracks)
            st.push_back(share_track(t, prev_seq));
        s.sequence_tracks.push_back(std::move(st));
    }
    return s;
}

void History::assign_sharing(Project &dst, const Project &src) {
    if (&dst == &src)
        return;
    dst.copy_meta_from(src);
    auto share_vec = [](std::vector<Track> &out, const std::vector<Track> &in) {
        if (out.size() != in.size()) {
            out = in;
            return;
        }
        for (std::size_t i = 0; i < in.size(); ++i) {
            if (out[i].id == in[i].id && track_equal(out[i], in[i]))
                continue;
            out[i] = in[i];
        }
    };
    share_vec(dst.tracks, src.tracks);
    if (dst.sequences.size() != src.sequences.size()) {
        dst.sequences = src.sequences;
        return;
    }
    for (std::size_t i = 0; i < src.sequences.size(); ++i)
        share_vec(dst.sequences[i].tracks, src.sequences[i].tracks);
}

void History::restore_tracks(Project &p, const TrackSnap &s) {
    const auto rev_keep = p.revision();
    (void)rev_keep;
    p = s.shell;
    p.tracks.clear();
    for (const auto &t : s.tracks)
        p.tracks.push_back(*t);
    for (std::size_t i = 0; i < p.sequences.size() && i < s.sequence_tracks.size(); ++i) {
        p.sequences[i].tracks.clear();
        for (const auto &t : s.sequence_tracks[i])
            p.sequences[i].tracks.push_back(*t);
    }
}

History::Entry History::capture(const Project &p, const std::string &label, const Entry *share_with) const {
    Entry e;
    e.shell = p;
    e.shell.tracks.clear();
    for (auto &seq : e.shell.sequences)
        seq.tracks.clear();
    e.label = label;
    e.revision = p.revision();
    const auto *prev = share_with ? &share_with->tracks : nullptr;
    for (const auto &t : p.tracks)
        e.tracks.push_back(share_track(t, prev));
    for (std::size_t i = 0; i < p.sequences.size(); ++i) {
        const auto *prev_seq =
            share_with && i < share_with->sequence_tracks.size() ? &share_with->sequence_tracks[i] : nullptr;
        std::vector<std::shared_ptr<Track>> st;
        for (const auto &t : p.sequences[i].tracks)
            st.push_back(share_track(t, prev_seq));
        e.sequence_tracks.push_back(std::move(st));
    }
    e.bytes = approx_bytes(e.shell) + label.size();
    std::map<const Track *, bool> seen;
    auto add = [&](const std::shared_ptr<Track> &t) {
        if (!t || seen[t.get()])
            return;
        seen[t.get()] = true;
        e.bytes += track_bytes(*t);
    };
    for (const auto &t : e.tracks)
        add(t);
    for (const auto &seq : e.sequence_tracks)
        for (const auto &t : seq)
            add(t);
    return e;
}

Project History::materialise(const Entry &e) {
    Project p = e.shell;
    p.tracks.clear();
    for (const auto &t : e.tracks)
        p.tracks.push_back(*t);
    for (std::size_t i = 0; i < p.sequences.size() && i < e.sequence_tracks.size(); ++i) {
        p.sequences[i].tracks.clear();
        for (const auto &t : e.sequence_tracks[i])
            p.sequences[i].tracks.push_back(*t);
    }
    return p;
}

void History::push(std::deque<Entry> &to, Entry e) {
    bytes_ += e.bytes;
    to.push_back(std::move(e));
}

void History::trim() {
    while (!undo_.empty() && (undo_.size() > limit_ || (bytes_ > budget_ && undo_.size() + redo_.size() > 1))) {
        if (undo_.size() > 1 || redo_.empty()) {
            bytes_ -= undo_.front().bytes;
            undo_.pop_front();
        } else {
            bytes_ -= redo_.front().bytes;
            redo_.pop_front();
        }
        if (undo_.size() == 1 && redo_.empty())
            break;
    }
}

void History::checkpoint(const Project &before, const std::string &label) {
    for (const auto &e : redo_)
        bytes_ -= e.bytes;
    redo_.clear();
    const Entry *prev = undo_.empty() ? nullptr : &undo_.back();
    push(undo_, capture(before, label, prev));
    trim();
}

void History::checkpoint(const TrackSnap &before, const std::string &label) {
    for (const auto &e : redo_)
        bytes_ -= e.bytes;
    redo_.clear();
    const Entry *prev = undo_.empty() ? nullptr : &undo_.back();
    Entry e;
    e.shell = before.shell;
    e.label = label;
    e.revision = before.shell.revision();
    const auto *prev_tracks = prev ? &prev->tracks : nullptr;
    for (const auto &t : before.tracks)
        e.tracks.push_back(t ? share_track(*t, prev_tracks) : t);
    for (std::size_t i = 0; i < before.sequence_tracks.size(); ++i) {
        const auto *prev_seq = prev && i < prev->sequence_tracks.size() ? &prev->sequence_tracks[i] : nullptr;
        std::vector<std::shared_ptr<Track>> st;
        for (const auto &t : before.sequence_tracks[i])
            st.push_back(t ? share_track(*t, prev_seq) : t);
        e.sequence_tracks.push_back(std::move(st));
    }
    e.bytes = approx_bytes(e.shell) + label.size();
    std::map<const Track *, bool> seen;
    auto add = [&](const std::shared_ptr<Track> &t) {
        if (!t || seen[t.get()])
            return;
        seen[t.get()] = true;
        e.bytes += track_bytes(*t);
    };
    for (const auto &t : e.tracks)
        add(t);
    for (const auto &seq : e.sequence_tracks)
        for (const auto &t : seq)
            add(t);
    push(undo_, std::move(e));
    trim();
}

void History::discard_last() {
    if (!undo_.empty()) {
        bytes_ -= undo_.back().bytes;
        undo_.pop_back();
    }
}

bool History::undo(Project &current) {
    if (undo_.empty())
        return false;
    Entry e = std::move(undo_.back());
    undo_.pop_back();
    bytes_ -= e.bytes;
    const Entry *prev = redo_.empty() ? nullptr : &redo_.back();
    push(redo_, capture(current, e.label, prev));
    restored_ = e.revision;
    current = materialise(e);
    current.touch();
    return true;
}

bool History::redo(Project &current) {
    if (redo_.empty())
        return false;
    Entry e = std::move(redo_.back());
    redo_.pop_back();
    bytes_ -= e.bytes;
    const Entry *prev = undo_.empty() ? nullptr : &undo_.back();
    push(undo_, capture(current, e.label, prev));
    restored_ = e.revision;
    current = materialise(e);
    current.touch();
    return true;
}

void History::clear() {
    undo_.clear();
    redo_.clear();
    bytes_ = 0;
}

}  // namespace lve
