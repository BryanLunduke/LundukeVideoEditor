// SPDX-License-Identifier: GPL-3.0-or-later

#include "timeline.hpp"

#include <algorithm>
#include <cstdio>

namespace lve {

int Project::add_track(TrackKind kind, const std::string &name) {
    Track t;
    t.id = next_id_++;
    t.kind = kind;
    t.name = name;
    tracks.push_back(t);
    touch();
    return t.id;
}

Track *Project::track(int track_id) {
    for (auto &t : tracks)
        if (t.id == track_id)
            return &t;
    return nullptr;
}

const Track *Project::track(int track_id) const {
    return const_cast<Project *>(this)->track(track_id);
}

Clip *Project::clip(int clip_id) {
    for (auto &t : tracks)
        for (auto &c : t.clips)
            if (c.id == clip_id)
                return &c;
    return nullptr;
}

const Clip *Project::clip(int clip_id) const {
    return const_cast<Project *>(this)->clip(clip_id);
}

Track *Project::track_of(int clip_id) {
    for (auto &t : tracks)
        for (auto &c : t.clips)
            if (c.id == clip_id)
                return &t;
    return nullptr;
}

bool Project::fits(const Track &track, const Clip &clip, int ignore_id, int ignore_id2) const {
    if (clip.start < 0 || clip.duration() <= 0)
        return false;
    for (const auto &c : track.clips) {
        if (c.id == ignore_id || c.id == ignore_id2)
            continue;
        if (clip.start < c.end() && c.start < clip.end())
            return false;
    }
    return true;
}

void Project::sort_track(Track &track) {
    std::sort(track.clips.begin(), track.clips.end(),
              [](const Clip &a, const Clip &b) { return a.start < b.start; });
}

int Project::add_clip(int track_id, Clip clip) {
    Track *t = track(track_id);
    if (!t)
        return 0;
    clip.id = next_id_++;
    if (!fits(*t, clip, 0, 0))
        return 0;
    t->clips.push_back(clip);
    sort_track(*t);
    touch();
    return clip.id;
}

bool Project::link(int a, int b) {
    Clip *ca = clip(a);
    Clip *cb = clip(b);
    if (!ca || !cb || a == b)
        return false;
    ca->link = b;
    cb->link = a;
    touch();
    return true;
}

void Project::unlink(int clip_id) {
    Clip *c = clip(clip_id);
    if (!c)
        return;
    if (Clip *p = clip(c->link))
        p->link = 0;
    c->link = 0;
    touch();
}

bool Project::move(int clip_id, Micros delta) {
    Clip *c = clip(clip_id);
    if (!c)
        return false;
    Clip *p = c->link ? clip(c->link) : nullptr;
    Track *tc = track_of(clip_id);
    Track *tp = p ? track_of(p->id) : nullptr;

    Clip moved = *c;
    moved.start += delta;
    if (!fits(*tc, moved, c->id, p ? p->id : 0))
        return false;
    if (p) {
        Clip pm = *p;
        pm.start += delta;
        if (!fits(*tp, pm, c->id, p->id))
            return false;
        p->start += delta;
        sort_track(*tp);
    }
    // sort_track may have moved c if tp == tc, so look it up again.
    clip(clip_id)->start += delta;
    sort_track(*tc);
    touch();
    return true;
}

bool Project::trim_in(int clip_id, Micros new_in) {
    Clip *c = clip(clip_id);
    if (!c)
        return false;
    const Micros delta = new_in - c->in;
    Clip *p = c->link ? clip(c->link) : nullptr;
    auto check = [&](Clip *x) {
        Clip t = *x;
        t.in += delta;
        t.start += delta;
        return t.in >= 0 && t.in < t.out && fits(*track_of(x->id), t, x->id, 0);
    };
    if (!check(c) || (p && !check(p)))
        return false;
    for (Clip *x : {c, p}) {
        if (!x)
            continue;
        x->in += delta;
        x->start += delta;
    }
    touch();
    return true;
}

bool Project::trim_out(int clip_id, Micros new_out) {
    Clip *c = clip(clip_id);
    if (!c)
        return false;
    const Micros delta = new_out - c->out;
    Clip *p = c->link ? clip(c->link) : nullptr;
    auto check = [&](Clip *x) {
        Clip t = *x;
        t.out += delta;
        return t.in < t.out && fits(*track_of(x->id), t, x->id, 0);
    };
    if (!check(c) || (p && !check(p)))
        return false;
    for (Clip *x : {c, p})
        if (x)
            x->out += delta;
    touch();
    return true;
}

int Project::split(int clip_id, Micros t) {
    Clip *c = clip(clip_id);
    if (!c || !c->covers(t) || t == c->start)
        return 0;
    auto split_one = [&](int id) -> int {
        Clip *x = clip(id);
        if (!x || !x->covers(t) || t == x->start)
            return 0;
        Clip right = *x;
        right.id = next_id_++;
        right.in = x->source_time(t);
        right.start = t;
        right.link = 0;
        x->out = x->source_time(t);
        Track *tr = track_of(id);
        tr->clips.push_back(right);
        sort_track(*tr);
        return right.id;
    };
    const int partner = c->link;
    const int right = split_one(clip_id);
    if (partner) {
        const int right_partner = split_one(partner);
        if (right && right_partner) {
            clip(right)->link = right_partner;
            clip(right_partner)->link = right;
        }
    }
    touch();
    return right;
}

Micros Project::duration() const {
    Micros d = 0;
    for (const auto &t : tracks)
        for (const auto &c : t.clips)
            d = std::max(d, c.end());
    return d;
}

std::vector<Layer> Project::layers_at(Micros t) const {
    std::vector<Layer> out;
    for (const auto &tr : tracks) {
        if (tr.kind == TrackKind::Audio || tr.hidden)
            continue;
        for (const auto &c : tr.clips) {
            if (c.covers(t)) {
                out.push_back({&tr, &c});
                break;
            }
        }
    }
    return out;
}

std::string Project::layer_key(Micros t) const {
    std::string key = std::to_string(revision_);
    char buf[64];
    for (const auto &l : layers_at(t)) {
        std::snprintf(buf, sizeof buf, "|%d", l.clip->id);
        key += buf;
    }
    return key;
}

}  // namespace lve
