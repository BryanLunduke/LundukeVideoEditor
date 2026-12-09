// SPDX-License-Identifier: GPL-3.0-or-later

#include "history.hpp"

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

std::size_t tracks_bytes(const std::vector<Track> &tracks) {
    std::size_t n = tracks.capacity() * sizeof(Track);
    for (const auto &t : tracks) {
        n += str_bytes(t.name) + (t.clips.capacity() - t.clips.size()) * sizeof(Clip);
        for (const auto &c : t.clips)
            n += clip_bytes(c);
    }
    return n;
}

std::size_t markers_bytes(const std::vector<Marker> &m) {
    std::size_t n = m.capacity() * sizeof(Marker);
    for (const auto &k : m)
        n += str_bytes(k.name);
    return n;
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

void History::push(std::deque<Entry> &to, Project p, const std::string &label) {
    const std::size_t b = approx_bytes(p) + label.size();
    to.push_back({std::move(p), label, b});
    bytes_ += b;
}

void History::trim() {
    // Oldest undo steps go first, then the far end of redo; the newest undo
    // step always stays.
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
    push(undo_, before, label);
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
    push(redo_, current, e.label);
    restored_ = e.project.revision();
    current = std::move(e.project);
    current.touch();
    return true;
}

bool History::redo(Project &current) {
    if (redo_.empty())
        return false;
    Entry e = std::move(redo_.back());
    redo_.pop_back();
    bytes_ -= e.bytes;
    push(undo_, current, e.label);
    restored_ = e.project.revision();
    current = std::move(e.project);
    current.touch();
    return true;
}

void History::clear() {
    undo_.clear();
    redo_.clear();
    bytes_ = 0;
}

}  // namespace lve
