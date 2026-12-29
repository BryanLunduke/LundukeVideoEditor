// SPDX-License-Identifier: GPL-3.0-or-later

#include "timeline.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <atomic>
#include <map>
#include <set>

namespace lve {

namespace {

double effect_param(const Effect &e, const char *key, double def) {
    auto it = e.params.find(key);
    return it == e.params.end() ? def : it->second;
}

double ease(double r) {
    r = std::clamp(r, 0.0, 1.0);
    return 1.0 - (1.0 - r) * (1.0 - r) * (1.0 - r);
}

std::atomic<std::uint64_t> g_revision{0};

}  // namespace

TextStyle default_caption_style() {
    TextStyle s;
    s.font = "Sans";
    s.size = 40;
    s.bold = false;
    s.align = 1;
    s.color = 0xffffffff;
    s.outline = 0xff000000;
    s.outline_width = 0;
    s.shadow = true;
    s.box = true;
    s.box_color = 0xa0000000;
    s.accent = 0;
    s.padding = 10;
    s.anim_in = TextAnim::None;
    s.anim_out = TextAnim::None;
    s.even_lines = true;
    return s;
}

const std::vector<std::string> &key_properties() {
    static const std::vector<std::string> props = {"opacity", "x", "y", "scale", "volume"};
    return props;
}

double Clip::rest_value(const std::string &prop) const {
    if (prop == "opacity")
        return xf.opacity;
    if (prop == "scale")
        return 1.0;
    if (prop == "volume")
        return volume;
    return 0.0;  // x, y offsets
}

double Clip::key_value(const std::string &prop, Micros t, double dflt) const {
    auto it = keys.find(prop);
    if (it == keys.end() || it->second.empty())
        return dflt;
    const auto &k = it->second;
    const Micros s = key_time(t);
    if (s <= k.front().t)
        return k.front().v;
    if (s >= k.back().t)
        return k.back().v;
    for (std::size_t i = 1; i < k.size(); ++i)
        if (s < k[i].t) {
            const double r = double(s - k[i - 1].t) / double(std::max<Micros>(1, k[i].t - k[i - 1].t));
            return k[i - 1].v + (k[i].v - k[i - 1].v) * r;
        }
    return k.back().v;
}

void Clip::set_key(const std::string &prop, Micros t, double v, Micros tolerance) {
    auto &k = keys[prop];
    const Micros s = key_time(t);
    const Micros tol = source_span(tolerance);
    for (auto &x : k)
        if (std::llabs(x.t - s) <= tol) {
            x.v = v;
            return;
        }
    k.push_back({s, v});
    std::sort(k.begin(), k.end(), [](const Key &a, const Key &b) { return a.t < b.t; });
}

bool Clip::remove_key(const std::string &prop, Micros t, Micros tolerance) {
    auto it = keys.find(prop);
    if (it == keys.end())
        return false;
    auto &k = it->second;
    const Micros s = key_time(t);
    const Micros tol = source_span(tolerance);
    auto best = k.end();
    for (auto x = k.begin(); x != k.end(); ++x)
        if (std::llabs(x->t - s) <= tol && (best == k.end() || std::llabs(x->t - s) < std::llabs(best->t - s)))
            best = x;
    if (best == k.end())
        return false;
    k.erase(best);
    if (k.empty())
        keys.erase(it);
    return true;
}

std::vector<Micros> Clip::key_timeline_times() const {
    std::set<Micros> times;
    for (const auto &kv : keys)
        for (const Key &k : kv.second) {
            const Micros kt = key_to_timeline(k.t);
            if (kt >= start && kt <= end())
                times.insert(kt);
        }
    return {times.begin(), times.end()};
}

Micros Clip::prev_key_time(Micros now) const {
    Micros best = -1;
    for (Micros t : key_timeline_times())
        if (t < now - 1000 && (best < 0 || t > best))
            best = t;
    return best;
}

Micros Clip::next_key_time(Micros now) const {
    Micros best = -1;
    for (Micros t : key_timeline_times())
        if (t > now + 1000 && (best < 0 || t < best))
            best = t;
    return best;
}

void Project::sync_nested_lengths() {
    auto clip_duration_for_out = [](const Clip &c, Micros out) -> Micros {
        if (c.hold > 0)
            return c.hold;
        if (c.speed == 1.0)
            return out - c.in;
        if (!std::isfinite(c.speed) || c.speed <= 0)
            return 0;
        return Micros(std::llround(double(out - c.in) / c.speed));
    };
    auto out_for_duration = [](const Clip &c, Micros dur) -> Micros {
        if (c.hold > 0)
            return c.out;
        if (c.speed == 1.0)
            return c.in + dur;
        if (!std::isfinite(c.speed) || c.speed <= 0)
            return c.out;
        return c.in + Micros(std::llround(double(dur) * c.speed));
    };
    auto room_after = [](const Track &t, const Clip &c) -> Micros {
        Micros next_start = -1;
        for (const Clip &o : t.clips) {
            if (o.id == c.id || o.start <= c.start)
                continue;
            if (next_start < 0 || o.start < next_start)
                next_start = o.start;
        }
        if (next_start < 0)
            return -1;
        return std::max<Micros>(0, next_start - c.start);
    };
    auto find_clip = [](std::vector<Track> &trs, int id) -> Clip * {
        for (Track &t : trs)
            for (Clip &c : t.clips)
                if (c.id == id)
                    return &c;
        return nullptr;
    };
    auto track_of_clip = [](std::vector<Track> &trs, int id) -> Track * {
        for (Track &t : trs)
            for (Clip &c : t.clips)
                if (c.id == id)
                    return &t;
        return nullptr;
    };
    auto follows = [](const Clip &c, Micros d) {
        return c.in == 0 && ((c.source_length == 0 && c.out == d) ||
                             (c.source_length > 0 && c.out == c.source_length));
    };
    auto sync_tracks = [&](std::vector<Track> &trs) {
        // Decide from the lengths present at the start of this pass. Updating
        // one partner first must not make the other look already trimmed.
        struct Pending {
            Clip *clip = nullptr;
            Micros out = 0;
            Micros source_length = 0;
        };
        std::vector<Pending> pending;
        for (Track &t : trs) {
            for (Clip &c : t.clips) {
                const int n = sequence_of(c.path);
                if (!n)
                    continue;
                const Micros d = sequence_duration(n);
                if (d <= 0)
                    continue;
                // Untrimmed nest: in at the start, and out still matches the
                // length we last followed. Legacy nests used source_length 0;
                // those follow only while out still equals the inner duration.
                if (follows(c, d)) {
                    Micros new_out = d;
                    Micros new_dur = clip_duration_for_out(c, new_out);
                    // Growing must not overlap the next clip on this track.
                    // Leave later clips where they are. Moving the neighbour
                    // away does not grow the nest again: out no longer equals
                    // source_length, so a later sync treats it as trimmed.
                    Micros room = room_after(t, c);
                    if (c.link) {
                        if (Clip *partner = find_clip(trs, c.link)) {
                            // Only a partner that is following the same nest
                            // shares this growth limit. A partner the user
                            // trimmed on its own does not cap or shrink it.
                            if (sequence_of(partner->path) == n && follows(*partner, d)) {
                                if (Track *pt = track_of_clip(trs, partner->id)) {
                                    const Micros partner_room = room_after(*pt, *partner);
                                    if (partner_room >= 0) {
                                        const Micros partner_limit = std::max(partner_room, c.duration());
                                        if (room < 0 || partner_limit < room)
                                            room = partner_limit;
                                    }
                                }
                            }
                        }
                    }
                    if (room >= 0 && new_dur > room && room > 0) {
                        // llround(room * speed) can make duration() 1–2 µs
                        // past the neighbour. Step the out-point back until
                        // the clip ends at or before the room.
                        new_out = out_for_duration(c, room);
                        while (new_out > c.in && clip_duration_for_out(c, new_out) > room)
                            --new_out;
                        if (clip_duration_for_out(c, new_out) > room)
                            new_out = c.out;
                    }
                    if (new_out > c.in)
                        pending.push_back({&c, new_out, d});
                } else if (c.source_length == 0) {
                    // Remember the inner length so a later growth is not
                    // mistaken for an untrimmed nest.
                    pending.push_back({&c, c.out, d});
                }
            }
        }
        for (const Pending &p : pending) {
            p.clip->out = p.out;
            p.clip->source_length = p.source_length;
        }
    };
    // Nested sequences can nest further; a few passes settle the lengths.
    for (int pass = 0; pass < 8; ++pass) {
        sync_tracks(tracks);
        for (Sequence &s : sequences)
            sync_tracks(s.tracks);
    }
}

void Project::touch() {
    sync_nested_lengths();
    revision_ = ++g_revision;
}

void Project::copy_meta_from(const Project &src) {
    if (this == &src)
        return;
    width = src.width;
    height = src.height;
    fps_num = src.fps_num;
    fps_den = src.fps_den;
    sample_rate = src.sample_rate;
    precision = src.precision;
    output_lut = src.output_lut;
    markers = src.markers;
    media = src.media;
    folders = src.folders;
    in_point = src.in_point;
    out_point = src.out_point;
    sequence_id = src.sequence_id;
    sequence_name = src.sequence_name;
    next_id_ = src.next_id_;
    revision_ = src.revision_;
    if (sequences.size() != src.sequences.size()) {
        sequences = src.sequences;
        for (auto &seq : sequences)
            seq.tracks.clear();
        return;
    }
    for (std::size_t i = 0; i < sequences.size(); ++i) {
        sequences[i].id = src.sequences[i].id;
        sequences[i].name = src.sequences[i].name;
        sequences[i].markers = src.sequences[i].markers;
        sequences[i].in_point = src.sequences[i].in_point;
        sequences[i].out_point = src.sequences[i].out_point;
    }
}

const Effect *Clip::effect(const std::string &type) const {
    for (const auto &e : effects)
        if (e.type == type && e.enabled)
            return &e;
    return nullptr;
}

int Project::add_track(TrackKind kind, const std::string &name) {
    Track t;
    t.id = next_id_++;
    t.kind = kind;
    t.name = name;
    tracks.push_back(t);
    touch();
    return t.id;
}

bool Project::remove_track(int track_id) {
    for (auto it = tracks.begin(); it != tracks.end(); ++it) {
        if (it->id != track_id)
            continue;
        if (!it->clips.empty())
            return false;
        tracks.erase(it);
        touch();
        return true;
    }
    return false;
}

int Project::count_tracks(TrackKind kind) const {
    int n = 0;
    for (const auto &t : tracks)
        n += t.kind == kind;
    return n;
}

Track *Project::track(int track_id) {
    for (auto &t : tracks)
        if (t.id == track_id)
            return &t;
    return nullptr;
}

const Track *Project::track(int track_id) const { return const_cast<Project *>(this)->track(track_id); }

Clip *Project::clip(int clip_id) {
    if (clip_id <= 0)
        return nullptr;
    for (auto &t : tracks)
        for (auto &c : t.clips)
            if (c.id == clip_id)
                return &c;
    return nullptr;
}

const Clip *Project::clip(int clip_id) const { return const_cast<Project *>(this)->clip(clip_id); }

Track *Project::track_of(int clip_id) {
    for (auto &t : tracks)
        for (auto &c : t.clips)
            if (c.id == clip_id)
                return &t;
    return nullptr;
}

const Track *Project::track_of(int clip_id) const { return const_cast<Project *>(this)->track_of(clip_id); }

bool Project::editable(int clip_id) const {
    const Track *t = track_of(clip_id);
    return t && !t->locked;
}

bool Project::fits(const Track &track, const Clip &clip, int ignore_id, int ignore_id2) const {
    if (track.captions && clip.kind != ClipKind::Text)
        return false;  // a captions track holds only captions
    if (clip.start < 0 || clip.duration() <= 0)
        return false;
    if (clip.kind == ClipKind::Media && (clip.in < 0 || (clip.source_length > 0 && clip.out > clip.source_length)))
        return false;
    for (const auto &c : track.clips) {
        if (c.id == ignore_id || c.id == ignore_id2 || c.id == clip.id)
            continue;
        if (clip.start < c.end() && c.start < clip.end())
            return false;
    }
    return true;
}

void Project::sort_track(Track &track) {
    std::stable_sort(track.clips.begin(), track.clips.end(),
                     [](const Clip &a, const Clip &b) { return a.start < b.start; });
}

int Project::add_clip(int track_id, Clip clip) {
    Track *t = track(track_id);
    if (!t || t->locked)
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
    if (ca->link && ca->link != b)
        unlink(a);
    if (cb->link && cb->link != a)
        unlink(b);
    ca = clip(a);
    cb = clip(b);
    ca->link = b;
    cb->link = a;
    ca->pair = b;
    cb->pair = a;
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

int Project::detach_audio(int clip_id) {
    Clip *c = clip(clip_id);
    if (!c)
        return 0;
    const Track *tc = track_of(clip_id);
    int audio_id = 0;
    if (tc->kind == TrackKind::Audio)
        audio_id = clip_id;
    else
        audio_id = c->link;
    Clip *a = clip(audio_id);
    if (!a)
        return 0;
    const Track *ta = track_of(audio_id);
    if (!ta || ta->kind != TrackKind::Audio || ta->locked)
        return 0;
    const Micros start = a->start, dur = a->duration();
    const int from = ta->id;
    // A new track if there is room, else the first other audio track with space.
    int target = 0;
    if (count_tracks(TrackKind::Audio) < kMaxAudioTracks) {
        target = add_track(TrackKind::Audio, "A" + std::to_string(count_tracks(TrackKind::Audio) + 1) + " Audio");
    } else {
        for (const auto &t : tracks)
            if (t.kind == TrackKind::Audio && t.id != from && !t.locked && is_free(t.id, start, dur)) {
                target = t.id;
                break;
            }
    }
    if (!target)
        return 0;
    unlink(audio_id);
    if (!move_to(audio_id, target, start, false))
        return 0;
    touch();
    return audio_id;
}

bool Project::move(int clip_id, Micros delta, bool with_link) {
    const Track *t = track_of(clip_id);
    if (!t)
        return false;
    const Clip *c = clip(clip_id);
    return move_to(clip_id, t->id, c->start + delta, with_link);
}

bool Project::move_to(int clip_id, int track_id, Micros new_start, bool with_link) {
    Clip *c = clip(clip_id);
    Track *from = track_of(clip_id);
    Track *to = track(track_id);
    if (!c || !from || !to || from->locked || to->locked)
        return false;
    if ((from->kind == TrackKind::Audio) != (to->kind == TrackKind::Audio))
        return false;
    const Micros delta = new_start - c->start;
    Clip *p = with_link && c->link ? clip(c->link) : nullptr;
    Track *tp = p ? track_of(p->id) : nullptr;
    if (p && tp->locked)
        return false;

    Clip moved = *c;
    moved.start = new_start;
    if (!fits(*to, moved, c->id, p ? p->id : 0))
        return false;
    if (p) {
        Clip pm = *p;
        pm.start += delta;
        if (!fits(*tp, pm, c->id, p->id))
            return false;
        // The partner may be on the target track (it cannot be, kinds differ,
        // but stay safe).
        if (tp == to && pm.start < moved.end() && moved.start < pm.end())
            return false;
        p->start += delta;
        sort_track(*tp);
    }
    // Remove from the old track, insert into the new one.
    for (auto it = from->clips.begin(); it != from->clips.end(); ++it) {
        if (it->id == clip_id) {
            from->clips.erase(it);
            break;
        }
    }
    to->clips.push_back(moved);
    sort_track(*to);
    if (from != to || delta != 0) {
        // A moved clip no longer joins its old neighbours.
    }
    touch();
    return true;
}

bool Project::trim_in(int clip_id, Micros new_in, bool with_link) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id))
        return false;
    const Micros delta = new_in - c->in;
    Clip *p = with_link && c->link ? clip(c->link) : nullptr;
    if (p && !editable(p->id))
        return false;
    // The out edge stays put on the timeline; at a speed other than 1 the
    // start moves by the timeline length of the change.
    auto trimmed = [&](const Clip *x) {
        Clip t = *x;
        const Micros end = t.end();
        if (t.hold > 0) {
            // A freeze frame keeps its frame; the edge changes its length.
            t.hold -= delta;
            if (t.hold <= 0)
                t.in = t.out;  // refused by the check below
        } else {
            t.in += delta;
        }
        t.start = end - t.duration();
        return t;
    };
    auto check = [&](Clip *x) {
        const Clip t = trimmed(x);
        return t.in < t.out && fits(*track_of(x->id), t, x->id, 0);
    };
    if (!check(c) || (p && !check(p)))
        return false;
    for (Clip *x : {c, p}) {
        if (!x)
            continue;
        const Clip t = trimmed(x);
        x->in = t.in;
        x->out = t.out;
        x->start = t.start;
        x->transition = std::min(x->transition, x->duration());
    }
    touch();
    return true;
}

bool Project::trim_out(int clip_id, Micros new_out, bool with_link, bool ripple) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id))
        return false;
    const Micros delta = new_out - c->out;
    if (delta == 0)
        return true;
    if (!ripple) {
        Clip *p = with_link && c->link ? clip(c->link) : nullptr;
        if (p && !editable(p->id))
            return false;
        auto apply = [&](Clip &t) {
            if (t.hold > 0)
                t.hold += delta;  // a freeze frame: the edge sets its length
            else
                t.out += delta;
        };
        auto check = [&](Clip *x) {
            Clip t = *x;
            apply(t);
            return t.in < t.out && t.duration() > 0 && fits(*track_of(x->id), t, x->id, 0);
        };
        if (!check(c) || (p && !check(p)))
            return false;
        for (Clip *x : {c, p})
            if (x)
                apply(*x);
        touch();
        return true;
    }
    // Ripple: work on a copy and keep it only if it is valid.
    Project tmp = *this;
    Clip *tc = tmp.clip(clip_id);
    const Micros old_end = tc->end();
    Micros shift_by = 0;
    std::set<int> trimmed = {clip_id};
    if (with_link && tc->link)
        trimmed.insert(tc->link);
    std::set<int> track_ids;
    for (int id : trimmed) {
        if (!tmp.editable(id))
            return false;
        track_ids.insert(tmp.track_of(id)->id);
        Clip *x = tmp.clip(id);
        const Micros was = x->end();
        if (x->hold > 0)
            x->hold += delta;
        else
            x->out += delta;
        if (x->duration() <= 0 || (x->kind == ClipKind::Media && x->source_length > 0 && x->out > x->source_length))
            return false;
        if (id == clip_id)
            shift_by = x->end() - was;
    }
    std::set<int> shift;
    for (int tid : track_ids)
        for (const auto &k : tmp.track(tid)->clips)
            if (!trimmed.count(k.id) && k.start >= old_end)
                shift.insert(k.id);
    for (int id : std::set<int>(shift)) {
        const Clip *k = tmp.clip(id);
        if (k->link && !trimmed.count(k->link))
            shift.insert(k->link);
    }
    for (int id : shift) {
        if (!tmp.editable(id))
            return false;
        tmp.clip(id)->start += shift_by;
    }
    for (auto &t : tmp.tracks)
        tmp.sort_track(t);
    if (!tmp.validate().empty())
        return false;
    tmp.touch();
    *this = std::move(tmp);
    return true;
}

int Project::split(int clip_id, Micros t, bool with_link) {
    Clip *c = clip(clip_id);
    if (!c || !c->covers(t) || t == c->start || !editable(clip_id))
        return 0;
    const int partner = with_link ? c->link : 0;
    if (partner && !editable(partner))
        return 0;
    auto split_one = [&](int id) -> int {
        Clip *x = clip(id);
        if (!x || !x->covers(t) || t == x->start)
            return 0;
        const Micros orig_end = x->end();
        Clip right = *x;
        right.id = next_id_++;
        right.in = x->source_time(t);
        right.start = t;
        if (x->hold > 0) {
            right.hold = orig_end - t;
            x->hold = t - x->start;
        }
        right.link = 0;
        right.pair = 0;
        right.transition = 0;
        // A fade in stays on the left half, a fade out on the right half.
        for (auto &e : right.effects)
            if (e.type == "fade" || e.type == "afade")
                e.params["in"] = 0;
        for (auto &e : x->effects)
            if (e.type == "fade" || e.type == "afade")
                e.params["out"] = 0;
        right.text.anim_in = TextAnim::None;
        x->text.anim_out = TextAnim::None;
        if (x->hold <= 0) {
            x->out = right.in;
            // At a speed other than 1, rounding could leave the halves a
            // microsecond apart or overlapping: the right half starts where
            // the left one ends and never reaches past the old end.
            right.start = x->end();
            while (right.end() > orig_end && right.out > right.in + 1)
                --right.out;
        }
        Track *tr = track_of(id);
        tr->clips.push_back(right);
        sort_track(*tr);
        return right.id;
    };
    if (!with_link && c->link)
        unlink(clip_id);
    const int right = split_one(clip_id);
    if (partner) {
        const int right_partner = split_one(partner);
        if (right && right_partner) {
            clip(right)->link = right_partner;
            clip(right_partner)->link = right;
            clip(right)->pair = right_partner;
            clip(right_partner)->pair = right;
        }
    }
    touch();
    return right;
}

int Project::split_all(Micros t) {
    std::vector<int> ids;
    for (const auto &tr : tracks) {
        if (tr.locked)
            continue;
        for (const auto &c : tr.clips)
            if (c.covers(t) && c.start != t)
                ids.push_back(c.id);
    }
    int n = 0;
    for (int id : ids) {
        const Clip *c = clip(id);
        if (!c || !c->covers(t) || c->start == t)
            continue;  // already split with its partner
        const bool with_link = c->link && editable(c->link);
        const Clip *partner = with_link ? clip(c->link) : nullptr;
        const bool both = partner && partner->covers(t) && partner->start != t;
        if (split(id, t, with_link))
            n += both ? 2 : 1;
    }
    return n;
}

bool Project::remove(int clip_id, bool with_link, bool ripple, bool *rippled) {
    if (rippled)
        *rippled = false;
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id))
        return false;
    std::set<int> ids = {clip_id};
    if (with_link && c->link && editable(c->link))
        ids.insert(c->link);
    const Micros cut_start = c->start, cut_end = c->end();

    auto erase = [](Project &p, const std::set<int> &rm) {
        for (int id : rm) {
            const Clip *x = p.clip(id);
            if (x && x->link && !rm.count(x->link))
                p.unlink(id);
        }
        for (auto &t : p.tracks)
            t.clips.erase(std::remove_if(t.clips.begin(), t.clips.end(), [&](const Clip &k) { return rm.count(k.id) > 0; }),
                          t.clips.end());
        for (auto &t : p.tracks)
            for (auto &k : t.clips)
                if (k.transition > 0 && !p.previous_adjacent(k.id))
                    k.transition = 0;
        p.touch();
    };

    if (ripple) {
        Project tmp = *this;
        std::set<int> track_ids;
        for (int id : ids)
            track_ids.insert(tmp.track_of(id)->id);
        erase(tmp, ids);
        const Micros d = cut_end - cut_start;
        std::set<int> shift;
        for (int tid : track_ids)
            for (const auto &k : tmp.track(tid)->clips)
                if (k.start >= cut_end)
                    shift.insert(k.id);
        for (int id : std::set<int>(shift)) {
            const Clip *k = tmp.clip(id);
            if (k->link)
                shift.insert(k->link);
        }
        bool ok = true;
        for (int id : shift) {
            if (!tmp.editable(id)) {
                ok = false;
                break;
            }
            tmp.clip(id)->start -= d;
        }
        if (ok) {
            for (auto &t : tmp.tracks)
                tmp.sort_track(t);
            // Markers after the cut move with the picture.
            for (auto &m : tmp.markers)
                if (m.time >= cut_end)
                    m.time -= d;
            if (tmp.validate().empty()) {
                *this = std::move(tmp);
                if (rippled)
                    *rippled = true;
                return true;
            }
        }
        // Something on a linked track is in the way: fall back to a plain delete.
    }
    erase(*this, ids);
    return true;
}

bool Project::gap_at(int track_id, Micros at, Micros *gap_start, Micros *gap_end) const {
    const Track *t = track(track_id);
    if (!t || t->clips.empty() || at < 0)
        return false;
    Micros a = 0, b = -1;
    if (at < t->clips.front().start) {
        a = 0;
        b = t->clips.front().start;
    } else {
        for (std::size_t i = 0; i + 1 < t->clips.size(); ++i) {
            if (at >= t->clips[i].end() && at < t->clips[i + 1].start) {
                a = t->clips[i].end();
                b = t->clips[i + 1].start;
                break;
            }
        }
    }
    if (b <= a)
        return false;
    if (gap_start)
        *gap_start = a;
    if (gap_end)
        *gap_end = b;
    return true;
}

bool Project::close_gap(int track_id, Micros at, bool with_link) {
    Micros gap_start = 0, gap_end = 0;
    if (!gap_at(track_id, at, &gap_start, &gap_end))
        return false;
    const Track *tr = track(track_id);
    if (!tr || tr->locked)
        return false;
    const Micros d = gap_end - gap_start;

    auto apply = [&](bool links) -> bool {
        Project tmp = *this;
        std::set<int> shift;
        for (const auto &k : tmp.track(track_id)->clips)
            if (k.start >= gap_end)
                shift.insert(k.id);
        if (shift.empty())
            return false;
        if (links) {
            for (int id : std::set<int>(shift)) {
                const Clip *k = tmp.clip(id);
                if (k && k->link)
                    shift.insert(k->link);
            }
        }
        for (int id : shift) {
            if (!tmp.editable(id))
                return false;
            tmp.clip(id)->start -= d;
            if (tmp.clip(id)->start < 0)
                return false;
        }
        for (auto &t : tmp.tracks)
            tmp.sort_track(t);
        for (auto &t : tmp.tracks)
            for (auto &k : t.clips)
                if (k.transition > 0 && !tmp.previous_adjacent(k.id))
                    k.transition = 0;
        if (!tmp.validate().empty())
            return false;
        // Markers after the gap move with the picture, like ripple delete.
        for (auto &m : tmp.markers)
            if (m.time >= gap_end)
                m.time -= d;
        *this = std::move(tmp);
        touch();
        return true;
    };

    // Linked partners stay in sync: if the linked shift is blocked, fail
    // rather than sliding only the clicked track.
    return apply(with_link);
}

bool Project::move_keys_at(int clip_id, Micros from, Micros to) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id) || c->keys.empty())
        return false;
    const Micros tol = frame_time(1) / 2;
    to = frame_floor(std::clamp(to, c->start, std::max(c->start, c->end() - 1)));
    from = frame_floor(from);
    if (std::llabs(from - to) <= tol)
        return false;
    std::vector<std::pair<std::string, double>> moved;
    for (auto &kv : c->keys) {
        for (const Key &k : kv.second) {
            const Micros kt = c->key_to_timeline(k.t);
            if (std::llabs(kt - from) <= tol)
                moved.push_back({kv.first, k.v});
        }
    }
    if (moved.empty())
        return false;
    for (const auto &m : moved)
        c->remove_key(m.first, from, tol);
    for (const auto &m : moved)
        c->set_key(m.first, to, m.second, 0);
    touch();
    return true;
}

bool Project::add_keys_at(int clip_id, Micros t) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id))
        return false;
    t = frame_floor(std::clamp(t, c->start, std::max(c->start, c->end() - 1)));
    const Micros tol = frame_time(1) / 2;
    const Track *tr = track_of(clip_id);
    const bool audio = tr && tr->kind == TrackKind::Audio;
    std::vector<std::string> props;
    if (c->keys.empty()) {
        props.push_back(audio ? "volume" : "opacity");
    } else {
        for (const auto &kv : c->keys)
            if (!kv.second.empty())
                props.push_back(kv.first);
    }
    bool any = false;
    for (const auto &prop : props) {
        bool on = false;
        if (c->has_keys(prop))
            for (const Key &k : c->keys.at(prop))
                if (std::llabs(c->key_to_timeline(k.t) - t) <= tol)
                    on = true;
        if (on)
            continue;
        c->set_key(prop, t, c->key_value(prop, t, c->rest_value(prop)), tol);
        any = true;
    }
    if (any)
        touch();
    return any;
}

bool Project::remove_keys_at(int clip_id, Micros t) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id) || c->keys.empty())
        return false;
    const Micros tol = frame_time(1) / 2;
    bool any = false;
    std::vector<std::string> props;
    for (const auto &kv : c->keys)
        props.push_back(kv.first);
    for (const auto &prop : props)
        if (c->remove_key(prop, t, tol))
            any = true;
    if (any)
        touch();
    return any;
}

bool Project::interpret_rate(int clip_id, double fps, double file_fps) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id) || c->kind != ClipKind::Media || file_fps <= 0 || fps < 0)
        return false;
    const double speed = fps > 0 ? fps / file_fps : 1.0;
    if (speed < kMinSpeed - 1e-9 || speed > kMaxSpeed + 1e-9)
        return false;
    Project tmp = *this;
    if (std::fabs(tmp.clip(clip_id)->speed - speed) > 1e-9 && !tmp.set_speed(clip_id, speed))
        return false;
    tmp.clip(clip_id)->interp.fps = fps;
    if (const int l = tmp.clip(clip_id)->link)
        if (Clip *p = tmp.clip(l))
            p->interp.fps = fps;
    *this = std::move(tmp);
    touch();
    return true;
}

bool Project::set_speed(int clip_id, double speed, bool with_link) {
    const Clip *c0 = clip(clip_id);
    if (!c0 || !editable(clip_id) || c0->kind != ClipKind::Media || c0->hold > 0)
        return false;
    speed = std::clamp(speed, kMinSpeed, kMaxSpeed);
    Project tmp = *this;
    std::set<int> ids = {clip_id};
    if (with_link && c0->link)
        ids.insert(c0->link);
    // Later clips on the changed tracks (and their partners) follow the
    // change in length, like a ripple trim.
    Micros old_end = c0->end();
    std::set<int> track_ids;
    for (int id : ids) {
        if (!tmp.editable(id))
            return false;
        track_ids.insert(tmp.track_of(id)->id);
    }
    std::set<int> shift;
    for (int tid : track_ids)
        for (const auto &k : tmp.track(tid)->clips)
            if (!ids.count(k.id) && k.start >= old_end - frame_time(1) / 2)
                shift.insert(k.id);
    for (int id : std::set<int>(shift)) {
        const Clip *k = tmp.clip(id);
        if (k->link && !ids.count(k->link))
            shift.insert(k->link);
    }
    for (int id : ids) {
        Clip *x = tmp.clip(id);
        x->speed = speed;
        x->transition = std::min(x->transition, x->duration());
    }
    const Micros delta = tmp.clip(clip_id)->end() - old_end;
    for (int id : shift) {
        if (!tmp.editable(id))
            return false;
        tmp.clip(id)->start += delta;
    }
    for (auto &t : tmp.tracks)
        tmp.sort_track(t);
    if (!tmp.validate().empty())
        return false;
    tmp.touch();
    *this = std::move(tmp);
    return true;
}

int Project::freeze_frame(int clip_id, Micros t, Micros length) {
    const Clip *c0 = clip(clip_id);
    if (!c0 || !editable(clip_id) || c0->kind != ClipKind::Media || length <= 0 || !c0->covers(t))
        return 0;
    const Track *tr0 = track_of(clip_id);
    if (!tr0->picture())
        return 0;
    Project tmp = *this;
    const int partner = c0->link;
    // Everything at or after t on the clip's track and its partner's track
    // moves right by `length` (after the split).
    std::set<int> track_ids = {tr0->id};
    if (partner)
        if (const Track *tp = track_of(partner))
            track_ids.insert(tp->id);
    int right = 0;
    if (t > c0->start) {
        right = tmp.split(clip_id, t, true);
        if (!right)
            return 0;
    } else {
        right = clip_id;  // at the very start: the freeze goes before the clip
    }
    std::set<int> shift;
    for (int tid : track_ids)
        for (const auto &k : tmp.track(tid)->clips)
            if (k.start >= t)
                shift.insert(k.id);
    for (int id : std::set<int>(shift)) {
        const Clip *k = tmp.clip(id);
        if (k->link)
            shift.insert(k->link);
    }
    for (int id : shift) {
        if (!tmp.editable(id))
            return 0;
        tmp.clip(id)->start += length;
    }
    for (auto &tr : tmp.tracks)
        tmp.sort_track(tr);
    const Clip *src = tmp.clip(right);
    Clip f = *src;
    f.hold = length;
    f.in = src->in;
    f.out = src->in + 1;
    f.start = t;
    f.speed = 1.0;
    f.link = 0;
    f.pair = 0;
    f.transition = 0;
    f.name = src->name + " (freeze)";
    // Keyframed values hold where they were at the frozen moment.
    for (auto &kv : f.keys) {
        const double v = src->key_value(kv.first, src->start, src->rest_value(kv.first));  // its frozen moment
        kv.second = {Key{f.in, v}};
    }
    // A still has no sound and no fades of its own.
    f.effects.erase(std::remove_if(f.effects.begin(), f.effects.end(),
                                   [](const Effect &e) { return e.type == "fade" || e.type == "afade"; }),
                    f.effects.end());
    // The right half no longer starts a transition from the left half.
    tmp.clip(right)->transition = 0;
    if (const Clip *rp = tmp.clip(tmp.clip(right)->link))
        tmp.clip(rp->id)->transition = 0;
    const int id = tmp.add_clip(tr0->id, f);
    if (!id || !tmp.validate().empty())
        return 0;
    // Markers after the freeze move with the picture.
    for (auto &m : tmp.markers)
        if (m.time >= t)
            m.time += length;
    tmp.touch();
    *this = std::move(tmp);
    return id;
}

const Clip *Project::previous_adjacent(int clip_id) const {
    const Track *t = track_of(clip_id);
    const Clip *c = clip(clip_id);
    if (!t || !c)
        return nullptr;
    const Micros tol = frame_time(1);
    const Clip *best = nullptr;
    for (const auto &k : t->clips) {
        if (k.id == c->id)
            break;
        best = &k;
    }
    if (best && std::llabs(best->end() - c->start) <= tol)
        return best;
    return nullptr;
}

const Clip *Project::next_adjacent(int clip_id) const {
    const Track *t = track_of(clip_id);
    const Clip *c = clip(clip_id);
    if (!t || !c)
        return nullptr;
    const Micros tol = frame_time(1);
    for (std::size_t i = 0; i + 1 < t->clips.size(); ++i)
        if (t->clips[i].id == clip_id) {
            const Clip &n = t->clips[i + 1];
            return std::llabs(n.start - c->end()) <= tol ? &n : nullptr;
        }
    return nullptr;
}

namespace {

// A clip's length changes at its end by `delta` (timeline).
void grow_end(Clip &c, Micros delta) {
    if (c.hold > 0)
        c.hold += delta;
    else
        c.out += c.source_span(delta);
}

// A clip's start moves by `delta` (timeline) and its in point with it, the
// end staying put.
void move_start(Clip &c, Micros delta) {
    if (c.hold > 0)
        c.hold -= delta;
    else
        c.in += c.source_span(delta);
    c.start += delta;
}

}  // namespace

bool Project::trim_valid(const std::set<int> &track_ids) const {
    const Micros frame = frame_time(1);
    for (int tid : track_ids) {
        const Track *t = track(tid);
        if (!t || t->locked)
            return false;
        for (std::size_t i = 0; i < t->clips.size(); ++i) {
            const Clip &c = t->clips[i];
            if (c.start < 0 || c.duration() < frame - 1)
                return false;
            if (c.hold == 0 && c.in >= c.out)
                return false;
            if (c.kind == ClipKind::Media && !is_sequence_path(c.path) &&
                (c.in < 0 || (c.source_length > 0 && c.out > c.source_length)))
                return false;
            if (i + 1 < t->clips.size() && c.end() > t->clips[i + 1].start + 1)
                return false;
        }
    }
    return true;
}

bool Project::roll(int clip_id, Micros delta, bool with_link) {
    const Clip *c0 = clip(clip_id);
    if (!c0 || !editable(clip_id) || delta == 0)
        return false;
    const Clip *n0 = next_adjacent(clip_id);
    if (!n0)
        return false;
    Project tmp = *this;
    std::set<int> tracks;
    auto roll_pair = [&](int left, int right) {
        Clip *l = tmp.clip(left);
        Clip *r = tmp.clip(right);
        const Micros cut = r->start + delta;
        grow_end(*l, delta);
        move_start(*r, delta);
        r->start = cut;  // keep the cut closed exactly
        r->transition = std::min({r->transition, r->duration(), l->duration()});
        tracks.insert(tmp.track_of(left)->id);
    };
    roll_pair(clip_id, n0->id);
    // Linked partners: roll their cut too when they meet the same way;
    // otherwise trim them so they stay in step with their pictures.
    if (with_link) {
        const int lp = c0->link, rp = n0->link;
        const Clip *lpc = lp ? clip(lp) : nullptr;
        const Clip *after = lp ? next_adjacent(lp) : nullptr;
        if (lpc && rp && after && after->id == rp) {
            roll_pair(lp, rp);
        } else {
            if (lpc) {
                grow_end(*tmp.clip(lp), delta);
                tracks.insert(tmp.track_of(lp)->id);
            }
            if (rp && clip(rp)) {
                move_start(*tmp.clip(rp), delta);
                tracks.insert(tmp.track_of(rp)->id);
            }
        }
    }
    if (!tmp.trim_valid(tracks))
        return false;
    *this = std::move(tmp);
    touch();
    return true;
}

bool Project::slip(int clip_id, Micros delta, bool with_link) {
    const Clip *c0 = clip(clip_id);
    if (!c0 || !editable(clip_id) || delta == 0 || c0->hold > 0 || c0->kind == ClipKind::Text ||
        c0->kind == ClipKind::Adjust)
        return false;
    Project tmp = *this;
    std::set<int> tracks;
    auto slip_one = [&](int id) {
        Clip *c = tmp.clip(id);
        c->in += delta;
        c->out += delta;
        // Keyframes keep their place on the timeline.
        for (auto &kv : c->keys)
            for (Key &k : kv.second)
                k.t += delta;
        tracks.insert(tmp.track_of(id)->id);
    };
    slip_one(clip_id);
    if (with_link && c0->link && clip(c0->link))
        slip_one(c0->link);
    if (!tmp.trim_valid(tracks))
        return false;
    *this = std::move(tmp);
    touch();
    return true;
}

bool Project::slide(int clip_id, Micros delta, bool with_link) {
    const Clip *c0 = clip(clip_id);
    if (!c0 || !editable(clip_id) || delta == 0)
        return false;
    Project tmp = *this;
    std::set<int> tracks;
    auto slide_one = [&](int id) {
        const Clip *prev = previous_adjacent(id);
        const Clip *next = next_adjacent(id);
        Clip *c = tmp.clip(id);
        c->start += delta;
        if (prev)
            grow_end(*tmp.clip(prev->id), delta);
        if (next) {
            Clip *n = tmp.clip(next->id);
            move_start(*n, delta);
            n->start = c->end();
            n->transition = std::min(n->transition, n->duration());
        }
        c->transition = prev ? std::min(c->transition, tmp.clip(prev->id)->duration()) : 0;
        tracks.insert(tmp.track_of(id)->id);
    };
    slide_one(clip_id);
    if (with_link && c0->link && clip(c0->link))
        slide_one(c0->link);
    if (!tmp.trim_valid(tracks))
        return false;
    *this = std::move(tmp);
    touch();
    return true;
}

Micros Project::set_transition(int clip_id, Micros length) {
    Clip *c = clip(clip_id);
    if (!c || !editable(clip_id))
        return -1;
    const Clip *prev = previous_adjacent(clip_id);
    if (!prev && length > 0)
        return -1;
    Micros len = std::max<Micros>(0, length);
    if (prev)
        len = std::min({len, prev->duration(), c->duration()});
    c->transition = len;
    if (c->link) {
        if (Clip *p = clip(c->link)) {
            const Clip *pp = previous_adjacent(p->id);
            p->transition = pp ? std::min({len, pp->duration(), p->duration()}) : 0;
        }
    }
    touch();
    return len;
}

bool Project::is_free(int track_id, Micros start, Micros dur, int ignore_id) const {
    const Track *t = track(track_id);
    if (!t || start < 0 || dur <= 0)
        return false;
    for (const auto &c : t->clips) {
        if (c.id == ignore_id)
            continue;
        if (start < c.end() && c.start < start + dur)
            return false;
    }
    return true;
}

std::vector<Micros> Project::snap_points(const std::vector<int> &exclude) const {
    std::vector<Micros> pts = {0};
    for (const auto &t : tracks)
        for (const auto &c : t.clips) {
            if (std::find(exclude.begin(), exclude.end(), c.id) != exclude.end())
                continue;
            pts.push_back(c.start);
            pts.push_back(c.end());
        }
    for (const auto &m : markers)
        pts.push_back(m.time);
    if (in_point >= 0)
        pts.push_back(in_point);
    if (out_point >= 0)
        pts.push_back(out_point);
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    return pts;
}

void Project::add_marker(Micros t, const std::string &name) {
    for (const auto &m : markers)
        if (m.time == t)
            return;
    markers.push_back({t, name});
    std::sort(markers.begin(), markers.end(), [](const Marker &a, const Marker &b) { return a.time < b.time; });
    touch();
}

bool Project::remove_marker_near(Micros t, Micros tolerance) {
    for (auto it = markers.begin(); it != markers.end(); ++it) {
        if (std::llabs(it->time - t) <= tolerance) {
            markers.erase(it);
            touch();
            return true;
        }
    }
    return false;
}

const MediaItem *Project::media_item(const std::string &path) const {
    for (const auto &m : media)
        if (m.path == path)
            return &m;
    return nullptr;
}

MediaItem *Project::media_item_mut(const std::string &path) {
    for (auto &m : media)
        if (m.path == path)
            return &m;
    return nullptr;
}

const MediaFolder *Project::folder(int id) const {
    for (const auto &f : folders)
        if (f.id == id)
            return &f;
    return nullptr;
}

int Project::add_folder(const std::string &name, int parent) {
    if (name.empty())
        return 0;
    if (parent && !folder(parent))
        return 0;
    MediaFolder f;
    f.id = next_id_++;
    f.name = name;
    f.parent = parent;
    folders.push_back(f);
    touch();
    return f.id;
}

bool Project::rename_folder(int id, const std::string &name) {
    if (name.empty())
        return false;
    for (auto &f : folders) {
        if (f.id == id) {
            if (f.name == name)
                return false;
            f.name = name;
            touch();
            return true;
        }
    }
    return false;
}

bool Project::delete_folder(int id) {
    const MediaFolder *f = folder(id);
    if (!f)
        return false;
    const int parent = f->parent;
    for (auto &m : media)
        if (m.folder == id)
            m.folder = parent;
    for (auto &c : folders)
        if (c.parent == id)
            c.parent = parent;
    folders.erase(std::remove_if(folders.begin(), folders.end(), [id](const MediaFolder &x) { return x.id == id; }),
                  folders.end());
    touch();
    return true;
}

bool Project::move_media_to_folder(const std::string &path, int folder_id) {
    if (folder_id && !folder(folder_id))
        return false;
    MediaItem *m = media_item_mut(path);
    if (!m || m->folder == folder_id)
        return false;
    m->folder = folder_id;
    touch();
    return true;
}

bool Project::set_media_label(const std::string &path, int label) {
    MediaItem *m = media_item_mut(path);
    label = std::clamp(label, 0, 7);
    if (!m || m->label == label)
        return false;
    m->label = label;
    touch();
    return true;
}

bool Project::set_media_favorite(const std::string &path, bool on) {
    MediaItem *m = media_item_mut(path);
    if (!m || m->favorite == on)
        return false;
    m->favorite = on;
    touch();
    return true;
}

void Project::add_media(const MediaItem &item) {
    for (auto &m : media) {
        if (m.path == item.path) {
            const int folder = m.folder, label = m.label;
            const bool favorite = m.favorite;
            const Micros added = m.added;
            m = item;
            m.folder = folder;
            m.label = label;
            m.favorite = favorite;
            m.added = added ? added : item.added;
            touch();
            return;
        }
    }
    MediaItem copy = item;
    if (copy.added <= 0)
        copy.added = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    media.push_back(copy);
    touch();
}

bool Project::media_used(const std::string &path) const {
    auto used_in = [&](const std::vector<Track> &trs) {
        for (const auto &t : trs)
            for (const auto &c : t.clips)
                if (c.path == path)
                    return true;
        return false;
    };
    if (used_in(tracks))
        return true;
    for (const auto &sq : sequences)
        if (used_in(sq.tracks))
            return true;
    return false;
}

int Project::relink(const std::string &from, const MediaItem &item) {
    int n = 0;
    auto relink_tracks = [&](std::vector<Track> &trs) {
        for (auto &t : trs)
            for (auto &c : t.clips)
                if (c.path == from) {
                    c.path = item.path;
                    if (c.kind == ClipKind::Media && item.duration > 0)
                        c.source_length = std::max(item.duration, c.out);
                    ++n;
                }
    };
    relink_tracks(tracks);
    for (auto &sq : sequences)
        relink_tracks(sq.tracks);
    bool had = false;
    for (auto it = media.begin(); it != media.end();) {
        if (it->path == from || it->path == item.path) {
            if (!had) {
                const int folder = it->folder, label = it->label;
                const bool favorite = it->favorite;
                const Micros added = it->added;
                *it = item;
                it->folder = folder;
                it->label = label;
                it->favorite = favorite;
                it->added = added;
                had = true;
                ++it;
            } else {
                it = media.erase(it);
            }
        } else {
            ++it;
        }
    }
    if (!had && n > 0)
        media.push_back(item);
    touch();
    return n;
}

std::vector<std::string> Project::missing_media() const {
    std::vector<std::string> out;
    auto add = [&](const std::string &p) {
        if (p.empty() || is_sequence_path(p) || std::find(out.begin(), out.end(), p) != out.end())
            return;
        if (FILE *f = std::fopen(p.c_str(), "rb")) {
            std::fclose(f);
            return;
        }
        out.push_back(p);
    };
    for (const auto &m : media)
        add(m.path);
    for (const auto &t : tracks)
        for (const auto &c : t.clips)
            add(c.path);
    for (const auto &sq : sequences)
        for (const auto &t : sq.tracks)
            for (const auto &c : t.clips)
                add(c.path);
    return out;
}

bool Project::remove_media(const std::string &path) {
    if (media_used(path))
        return false;
    for (auto it = media.begin(); it != media.end(); ++it) {
        if (it->path == path) {
            media.erase(it);
            touch();
            return true;
        }
    }
    return false;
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
        if (!tr.picture() || tr.hidden)
            continue;
        for (std::size_t j = 0; j < tr.clips.size(); ++j) {
            const Clip &c = tr.clips[j];
            if (!c.covers(t))
                continue;
            if (c.transition > 0 && t < c.start + c.transition && transition_lead(c) == 0) {
                if (const Clip *prev = previous_adjacent(c.id))
                    out.push_back({&tr, prev, true});
            }
            // A transition played before the cut (see transition_lead): the
            // next clip comes in over this one's last moments.
            if (j + 1 < tr.clips.size()) {
                const Clip &n = tr.clips[j + 1];
                const Micros lead = transition_lead(n);
                if (lead > 0 && t >= n.start - lead && previous_adjacent(n.id) == &c) {
                    out.push_back({&tr, &c, true});
                    out.push_back({&tr, &n, false});
                    break;
                }
            }
            out.push_back({&tr, &c, false});
            break;
        }
    }
    return out;
}

LayerState Project::layer_state(const Layer &layer, Micros t) const {
    LayerState s;
    const Clip &c = *layer.clip;
    s.alpha = std::clamp(c.key_value("opacity", t, c.xf.opacity), 0.0, 1.0);
    s.dx = c.key_value("x", t, 0.0);
    s.dy = c.key_value("y", t, 0.0);
    if (layer.outgoing)
        return s;
    const double since = double(t - c.start) / kSecond;
    const double until = double(c.end() - t) / kSecond;
    if (const Effect *f = c.effect("fade")) {
        const double fin = effect_param(*f, "in", 1.0);
        const double fout = effect_param(*f, "out", 1.0);
        if (fin > 0 && since < fin && t >= c.start)  // (before the start: a transition's lead)
            s.alpha *= std::clamp(since / fin, 0.0, 1.0);
        if (fout > 0 && until < fout)
            s.alpha *= std::clamp(until / fout, 0.0, 1.0);
    }
    const double r = transition_progress(c, t);
    if (r >= 0) {
        switch (c.transition_type) {
        case TransitionType::Crossfade:
            s.alpha *= r;
            break;
        case TransitionType::DipBlack:
        case TransitionType::DipWhite:
            // First half: the solid layer covers the outgoing clip. Second
            // half: the incoming clip fades up over it.
            s.alpha *= std::clamp((r - 0.5) * 2.0, 0.0, 1.0);
            break;
        case TransitionType::Wipe:
            s.wipe = r;
            break;
        case TransitionType::Slide:
            s.dx += (1.0 - ease(r)) * width;
            break;
        }
    }
    if (c.kind == ClipKind::Text) {
        const bool in_roll = c.text.anim_in == TextAnim::Roll;
        const bool in_crawl = c.text.anim_in == TextAnim::Crawl;
        const bool out_roll = c.text.anim_out == TextAnim::Roll;
        const bool out_crawl = c.text.anim_out == TextAnim::Crawl;
        const bool roll = in_roll || out_roll;
        const bool crawl = in_crawl || out_crawl;
        if (roll || crawl) {
            // Whole-clip travel: start just off one edge, finish just off
            // the opposite edge. Preview and export share this.
            // Roll and Crawl on the same title split the clip: the in
            // animation runs the first half, the out animation the second,
            // so they never travel diagonally together.
            const double dur = std::max(1e-6, double(c.duration()) / kSecond);
            const double p = std::clamp(since / dur, 0.0, 1.0);
            bool do_roll = roll, do_crawl = crawl;
            double travel = p;
            if (roll && crawl) {
                if (p < 0.5) {
                    do_roll = in_roll;
                    do_crawl = in_crawl;
                    travel = p * 2.0;
                } else {
                    do_roll = out_roll;
                    do_crawl = out_crawl;
                    travel = (p - 0.5) * 2.0;
                }
            }
            if (do_roll) {
                const double visual_y = height - travel * (2.0 * height);
                s.dy += visual_y - c.xf.y;
            }
            if (do_crawl) {
                const double visual_x = width - travel * (2.0 * width);
                s.dx += visual_x - c.xf.x;
            }
        } else {
            const double anim = std::min(0.5, double(c.duration()) / kSecond / 3.0);
            if (anim > 0) {
                if (c.text.anim_in != TextAnim::None && since < anim) {
                    const double r = since / anim;
                    s.alpha *= std::clamp(r, 0.0, 1.0);
                    if (c.text.anim_in == TextAnim::SlideUp)
                        s.dy += (1.0 - ease(r)) * 40.0;
                }
                if (c.text.anim_out != TextAnim::None && until < anim) {
                    const double r = until / anim;
                    s.alpha *= std::clamp(r, 0.0, 1.0);
                    if (c.text.anim_out == TextAnim::SlideUp)
                        s.dy -= (1.0 - ease(r)) * 40.0;
                }
            }
        }
    }
    s.alpha = std::clamp(s.alpha, 0.0, 1.0);
    return s;
}

Micros Project::tail_media(const Clip &c) {
    if (c.kind != ClipKind::Media || c.hold > 0 || c.source_length <= 0)
        return -1;
    return std::max<Micros>(0, c.source_length - c.out);
}

Micros Project::transition_lead(const Clip &c) const {
    if (c.transition <= 0 || c.kind != ClipKind::Media || c.hold > 0)
        return 0;
    const Clip *prev = previous_adjacent(c.id);
    if (!prev)
        return 0;
    const Micros tail = tail_media(*prev);
    if (tail < 0 || tail >= prev->source_span(c.transition))
        return 0;  // the outgoing clip has enough media after its out point
    if (c.in < c.source_span(c.transition))
        return 0;  // and the incoming one none before its in point
    if (c.start - c.transition < prev->start)
        return 0;  // the outgoing clip is shorter than the transition
    return c.transition;
}

double Project::transition_progress(const Clip &c, Micros t) const {
    if (c.transition <= 0 || !previous_adjacent(c.id))
        return -1;
    const Micros from = c.start - transition_lead(c);
    if (t < from || t - from >= c.transition)
        return -1;
    return std::clamp(double(t - from) / double(c.transition), 0.0, 1.0);
}

double Project::dip_alpha(const Clip &incoming, Micros t) const {
    if (incoming.transition_type != TransitionType::DipBlack && incoming.transition_type != TransitionType::DipWhite)
        return 0;
    const double r = transition_progress(incoming, t);
    if (r < 0)
        return 0;
    return std::clamp(r * 2.0, 0.0, 1.0);
}

const char *transition_name(TransitionType t) {
    switch (t) {
    case TransitionType::Crossfade: return "Crossfade";
    case TransitionType::DipBlack: return "Dip to black";
    case TransitionType::DipWhite: return "Dip to white";
    case TransitionType::Wipe: return "Wipe";
    case TransitionType::Slide: return "Slide";
    }
    return "Crossfade";
}

const char *transition_key(TransitionType t) {
    switch (t) {
    case TransitionType::Crossfade: return "crossfade";
    case TransitionType::DipBlack: return "dip-black";
    case TransitionType::DipWhite: return "dip-white";
    case TransitionType::Wipe: return "wipe";
    case TransitionType::Slide: return "slide";
    }
    return "crossfade";
}

bool transition_from_key(const std::string &key, TransitionType &out) {
    for (int i = 0; i < kTransitionTypes; ++i)
        if (key == transition_key(TransitionType(i))) {
            out = TransitionType(i);
            return true;
        }
    return false;
}

bool Project::needs_alpha(const Clip &c) const {
    if (c.xf.opacity < 0.999 || (c.transition > 0 && c.transition_type != TransitionType::Slide))
        return true;
    if (c.has_keys("opacity"))
        return true;
    if (const Effect *f = c.effect("fade"))
        if (effect_param(*f, "in", 1.0) > 0 || effect_param(*f, "out", 1.0) > 0)
            return true;
    if (c.kind == ClipKind::Text && (c.text.anim_in != TextAnim::None || c.text.anim_out != TextAnim::None))
        return true;
    if (const Effect *k = c.effect("chroma"))
        if (k->enabled)
            return true;
    return false;
}

bool Project::audible(const Track &track) const {
    if (track.muted)
        return false;
    bool any_solo = false;
    for (const auto &t : tracks)
        any_solo |= t.kind == TrackKind::Audio && t.solo;
    return !any_solo || track.solo;
}

std::string Project::validate() const {
    std::set<int> ids;
    std::set<int> seq_ids;
    char buf[160];
    if (!seq_ids.insert(sequence_id).second)
        return "duplicate sequence id " + std::to_string(sequence_id);
    for (const Sequence &s : sequences)
        if (!seq_ids.insert(s.id).second)
            return "duplicate sequence id " + std::to_string(s.id);

    auto clip_in = [](const std::vector<Track> &tr, int clip_id) -> const Clip * {
        for (const Track &t : tr)
            for (const Clip &c : t.clips)
                if (c.id == clip_id)
                    return &c;
        return nullptr;
    };
    auto validate_tracks = [&](const std::vector<Track> &tr) -> std::string {
        for (const auto &t : tr) {
            if (!ids.insert(t.id).second)
                return "duplicate track id " + std::to_string(t.id);
            std::vector<Clip> ordered = t.clips;
            std::stable_sort(ordered.begin(), ordered.end(),
                             [](const Clip &a, const Clip &b) { return a.start < b.start; });
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                const Clip &c = ordered[i];
                if (!ids.insert(c.id).second)
                    return "duplicate clip id " + std::to_string(c.id);
                // Bound the times before any arithmetic on them: a huge start
                // overflowed Clip::end() (review-1 B7). 100 hours is far past any
                // real edit.
                constexpr Micros kMaxTime = Micros(100) * 3600 * kSecond;
                if (c.start < 0 || c.start > kMaxTime || c.in < -kMaxTime || c.in > kMaxTime || c.out < -kMaxTime ||
                    c.out > kMaxTime || c.hold < 0 || c.hold > kMaxTime || !std::isfinite(c.speed) || c.speed <= 0) {
                    std::snprintf(buf, sizeof buf, "clip %d has a bad range", c.id);
                    return buf;
                }
                if (c.duration() <= 0 || c.start < 0) {
                    std::snprintf(buf, sizeof buf, "clip %d has a bad range", c.id);
                    return buf;
                }
                if (i > 0 && ordered[i - 1].end() > c.start) {
                    std::snprintf(buf, sizeof buf, "clips %d and %d overlap on track %d", ordered[i - 1].id, c.id, t.id);
                    return buf;
                }
                if (c.id >= next_id_)
                    return "clip id beyond next id";
                if (const int n = sequence_of(c.path)) {
                    if (!seq_ids.count(n)) {
                        std::snprintf(buf, sizeof buf, "clip %d nests missing sequence %d", c.id, n);
                        return buf;
                    }
                }
            }
        }
        for (const auto &t : tr)
            for (const auto &c : t.clips) {
                if (!c.link)
                    continue;
                const Clip *p = clip_in(tr, c.link);
                if (!p || p->link != c.id) {
                    std::snprintf(buf, sizeof buf, "clip %d has a broken link to %d", c.id, c.link);
                    return buf;
                }
            }
        return {};
    };

    if (std::string err = validate_tracks(tracks); !err.empty())
        return err;
    for (const Sequence &s : sequences)
        if (std::string err = validate_tracks(s.tracks); !err.empty())
            return err;

    // Nested sequences must not cycle (A→A or A→B→A). nest_sequence refuses
    // this in the editor; a hand-edited or corrupt .lve can still contain it.
    std::map<int, std::vector<int>> edges;
    auto collect = [&](int from, const std::vector<Track> &tr) {
        for (const Track &t : tr)
            for (const Clip &c : t.clips)
                if (const int n = sequence_of(c.path))
                    edges[from].push_back(n);
    };
    collect(sequence_id, tracks);
    for (const Sequence &s : sequences)
        collect(s.id, s.tracks);
    std::map<int, int> colour;  // 0 white, 1 visiting, 2 done
    std::vector<int> stack;
    auto dfs = [&](auto &&self, int u) -> bool {
        colour[u] = 1;
        stack.push_back(u);
        for (int v : edges[u]) {
            if (colour[v] == 1)
                return true;
            if (colour[v] == 0 && self(self, v))
                return true;
        }
        stack.pop_back();
        colour[u] = 2;
        return false;
    };
    for (int id : seq_ids)
        if (colour[id] == 0 && dfs(dfs, id))
            return "nested sequences form a cycle";
    return {};
}

bool Project::move_many(const std::vector<int> &ids, Micros delta, bool with_link) {
    std::set<int> all;
    for (int id : ids) {
        const Clip *c = clip(id);
        if (!c)
            continue;
        all.insert(id);
        if (with_link && c->link)
            all.insert(c->link);
    }
    if (all.empty())
        return false;
    if (delta == 0)
        return true;
    Project tmp = *this;
    for (int id : all) {
        if (!tmp.editable(id))
            return false;
        Clip *c = tmp.clip(id);
        c->start += delta;
        if (c->start < 0)
            return false;
    }
    for (auto &t : tmp.tracks)
        tmp.sort_track(t);
    // A clip that now starts right after a different clip keeps no stale
    // transition from a neighbour it left.
    for (auto &t : tmp.tracks)
        for (auto &k : t.clips)
            if (k.transition > 0 && !tmp.previous_adjacent(k.id))
                k.transition = 0;
    if (!tmp.validate().empty())
        return false;
    tmp.touch();
    *this = std::move(tmp);
    return true;
}

int Project::remove_many(const std::vector<int> &ids, bool with_link, bool ripple) {
    // Latest first, so each ripple closes its own gap.
    std::vector<std::pair<Micros, int>> order;
    for (int id : ids)
        if (const Clip *c = clip(id))
            order.push_back({c->start, id});
    std::sort(order.begin(), order.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    int n = 0;
    for (const auto &o : order) {
        if (!clip(o.second))
            continue;  // went with a linked partner
        if (remove(o.second, with_link, ripple))
            ++n;
    }
    return n;
}

ClipBundle Project::copy_clips(const std::vector<int> &ids, bool with_link) const {
    std::set<int> all;
    for (int id : ids) {
        const Clip *c = clip(id);
        if (!c)
            continue;
        all.insert(id);
        if (with_link && c->link)
            all.insert(c->link);
    }
    ClipBundle b;
    bool first = true;
    for (const auto &t : tracks)
        for (const auto &c : t.clips) {
            if (!all.count(c.id))
                continue;
            b.items.push_back({t.id, t.kind, c});
            b.origin = first ? c.start : std::min(b.origin, c.start);
            b.end = first ? c.end() : std::max(b.end, c.end());
            first = false;
        }
    return b;
}

std::string Project::default_track_name(TrackKind kind) const {
    const std::string base = kind == TrackKind::Audio ? "Audio " : kind == TrackKind::Overlay ? "Titles " : "Video ";
    return base + std::to_string(count_tracks(kind) + 1);
}

int Project::add_track_sorted(TrackKind kind, const std::string &name) {
    if (count_tracks(kind) >= max_tracks(kind))
        return 0;
    const int id = add_track(kind, name.empty() ? default_track_name(kind) : name);
    if (kind == TrackKind::Video) {
        // Video tracks sit under the overlay tracks.
        Track tr = tracks.back();
        tracks.pop_back();
        std::size_t pos = 0;
        for (std::size_t i = 0; i < tracks.size(); ++i)
            if (tracks[i].kind == TrackKind::Video)
                pos = i + 1;
        tracks.insert(tracks.begin() + std::ptrdiff_t(pos), tr);
    }
    return id;
}

std::vector<int> Project::paste(const ClipBundle &bundle, Micros at) {
    if (bundle.empty())
        return {};
    Project tmp = *this;
    const Micros delta = std::max<Micros>(0, at) - bundle.origin;
    // Group by source track, keeping the project's track order.
    std::vector<int> groups;
    for (const auto &it : bundle.items)
        if (std::find(groups.begin(), groups.end(), it.track) == groups.end())
            groups.push_back(it.track);
    std::map<int, int> new_id;  // old clip id -> pasted id
    std::vector<int> made;
    for (int g : groups) {
        std::vector<Clip> clips;
        TrackKind kind = TrackKind::Video;
        for (const auto &it : bundle.items)
            if (it.track == g) {
                Clip c = it.clip;
                c.start += delta;
                clips.push_back(c);
                kind = it.kind;
            }
        auto fits_on = [&](const Track &t) {
            if (t.locked || t.kind != kind)
                return false;
            for (const auto &c : clips)
                if (!tmp.is_free(t.id, c.start, c.duration()))
                    return false;
            return true;
        };
        int target = 0;
        if (const Track *src = tmp.track(g); src && fits_on(*src))
            target = g;
        for (std::size_t i = 0; !target && i < tmp.tracks.size(); ++i)
            if (fits_on(tmp.tracks[i]))
                target = tmp.tracks[i].id;
        if (!target)
            target = tmp.add_track_sorted(kind);
        if (!target)
            return {};
        for (const auto &c : clips) {
            Clip copy = c;
            const int old = c.id;
            const int id = tmp.add_clip(target, copy);
            if (!id)
                return {};
            new_id[old] = id;
            made.push_back(id);
        }
    }
    for (int id : made) {
        Clip *c = tmp.clip(id);
        auto l = new_id.find(c->link);
        c->link = l != new_id.end() ? l->second : 0;
        auto pr = new_id.find(c->pair);
        c->pair = pr != new_id.end() ? pr->second : 0;
    }
    for (int id : made) {
        Clip *c = tmp.clip(id);
        if (c->transition > 0 && !tmp.previous_adjacent(id))
            c->transition = 0;
    }
    if (!tmp.validate().empty())
        return {};
    tmp.touch();
    *this = std::move(tmp);
    return made;
}

int Project::three_point(const Clip &src, int vtrack, int atrack, Micros at, bool overwrite) {
    const Micros len = src.duration();
    if (len <= 0 || at < 0 || (!vtrack && !atrack))
        return 0;
    Project t = *this;
    std::vector<int> targets;
    if (vtrack) {
        const Track *tr = t.track(vtrack);
        if (!tr || tr->locked || !tr->picture() || tr->captions)
            return 0;
        targets.push_back(vtrack);
    }
    if (atrack) {
        const Track *tr = t.track(atrack);
        if (!tr || tr->locked || tr->kind != TrackKind::Audio)
            return 0;
        targets.push_back(atrack);
    }
    auto under = [&](int track_id, Micros x) -> int {
        for (const Clip &c : t.track(track_id)->clips)
            if (c.start < x && x < c.end())
                return c.id;
        return 0;
    };
    const Micros end = at + len;
    if (overwrite) {
        for (int tid : targets) {
            for (Micros x : {at, end})
                if (const int id = under(tid, x); id && !t.split(id, x, false))
                    return 0;
            std::vector<int> gone;
            for (const Clip &c : t.track(tid)->clips)
                if (c.start >= at && c.end() <= end)
                    gone.push_back(c.id);
            for (int id : gone) {
                t.unlink(id);
                if (!t.remove(id, false))
                    return 0;
            }
        }
    } else {
        // Sync lock: every unlocked track opens up at the insert point, so
        // a clip spanning it on any of them is split and its right half
        // moves with the rest. Locked tracks stay as they are.
        t.split_all(at);
        for (int tid : targets)
            if (under(tid, at))
                return 0;
        for (Track &tr : t.tracks) {
            if (tr.locked)
                continue;
            const bool target = std::find(targets.begin(), targets.end(), tr.id) != targets.end();
            for (Clip &c : tr.clips)
                if (c.start >= at) {
                    // The clip right at the cut gets a new neighbour: no
                    // transition from the inserted clip it never had.
                    if (target && c.start == at)
                        c.transition = 0;
                    c.start += len;
                }
        }
        for (Marker &m : t.markers)
            if (m.time >= at)
                m.time += len;
    }
    Clip c = src;
    c.id = 0;
    c.link = c.pair = 0;
    c.start = at;
    c.transition = 0;
    int vid = 0, aid = 0;
    if (vtrack) {
        vid = t.add_clip(vtrack, c);
        if (!vid)
            return 0;
    }
    if (atrack) {
        Clip a = c;
        a.kind = ClipKind::Media;
        a.grade = Grade{};
        a.interp = Interpret{};
        a.effects.clear();
        a.keys.erase("opacity");
        a.keys.erase("x");
        a.keys.erase("y");
        a.keys.erase("scale");
        aid = t.add_clip(atrack, a);
        if (!aid)
            return 0;
    }
    if (vid && aid)
        t.link(vid, aid);
    if (!t.validate().empty())
        return 0;
    t.touch();
    *this = std::move(t);
    return vid ? vid : aid;
}

bool Project::replace_media(int clip_id, const MediaItem &m, Micros src_in) {
    if (!editable(clip_id))
        return false;
    Project t = *this;
    Clip *c = t.clip(clip_id);
    const Track *tr = t.track_of(clip_id);
    const bool audio_track = tr->kind == TrackKind::Audio;
    if (c->kind != ClipKind::Media && c->kind != ClipKind::Image)
        return false;
    if (audio_track ? !m.has_audio : (m.type == MediaType::Audio))
        return false;
    const int partner = c->link;
    auto apply = [&](Clip &x) -> bool {
        const Micros dur = x.duration();
        x.path = m.path;
        x.name = m.name;
        x.interp = Interpret{};
        if (m.type == MediaType::Image) {
            x.kind = ClipKind::Image;
            x.in = 0;
            x.out = dur;
            x.speed = 1.0;
            x.hold = 0;
            x.source_length = 0;
            return true;
        }
        x.kind = ClipKind::Media;
        x.source_length = m.duration;
        if (x.hold > 0) {
            x.in = std::max<Micros>(0, src_in);
            x.out = x.in + std::max<Micros>(1, x.out - x.in);
            return m.duration <= 0 || x.in < m.duration;
        }
        const Micros span = x.source_span(dur);
        x.in = std::max<Micros>(0, src_in);
        x.out = x.in + span;
        if (m.duration > 0 && x.out > m.duration + 1000)
            return false;
        // Keyframes stay on the same timeline moments.
        return true;
    };
    const Micros old_in = c->in;
    if (!apply(*c))
        return false;
    // Keys are stored in source time: shift by the change of in point.
    const Micros shift = c->in - old_in;
    for (auto &[prop, ks] : c->keys)
        for (Key &k : ks)
            k.t += shift;
    if (partner) {
        Clip *p2 = t.clip(partner);
        if (p2 && m.has_audio && m.type != MediaType::Image && t.editable(partner)) {
            const Micros pin = p2->in;
            if (!apply(*p2))
                return false;
            for (auto &[prop, ks] : p2->keys)
                for (Key &k : ks)
                    k.t += p2->in - pin;
        } else {
            t.unlink(clip_id);
        }
    }
    if (!t.media_item(m.path))
        t.add_media(m);
    if (!t.validate().empty())
        return false;
    t.touch();
    *this = std::move(t);
    return true;
}

// ---------------------------------------------------------------- FW8 sequences

namespace {
const std::vector<Track> *tracks_of_sequence(const Project &p, int id) {
    if (id == p.sequence_id)
        return &p.tracks;
    for (const Sequence &s : p.sequences)
        if (s.id == id)
            return &s.tracks;
    return nullptr;
}
}  // namespace

std::vector<int> Project::sequence_ids() const {
    std::vector<int> v{sequence_id};
    for (const Sequence &s : sequences)
        v.push_back(s.id);
    std::sort(v.begin(), v.end());
    return v;
}

std::string Project::sequence_title(int id) const {
    if (id == sequence_id)
        return sequence_name;
    for (const Sequence &s : sequences)
        if (s.id == id)
            return s.name;
    return {};
}

Micros Project::sequence_duration(int id) const {
    const auto *tr = tracks_of_sequence(*this, id);
    Micros d = 0;
    if (tr)
        for (const Track &t : *tr)
            for (const Clip &c : t.clips)
                d = std::max(d, c.end());
    return d;
}

int Project::new_sequence(const std::string &name) {
    const auto ids = sequence_ids();
    Sequence s;
    s.id = ids.back() + 1;
    s.name = name.empty() ? "Sequence " + std::to_string(s.id) : name;
    Track v;
    v.id = next_id_++;
    v.kind = TrackKind::Video;
    v.name = "Video 1";
    Track a;
    a.id = next_id_++;
    a.kind = TrackKind::Audio;
    a.name = "Audio 1";
    s.tracks = {v, a};
    sequences.push_back(s);
    touch();
    return s.id;
}

int Project::duplicate_sequence(int id, const std::string &name) {
    const auto *src = tracks_of_sequence(*this, id);
    if (!src)
        return 0;
    Sequence s;
    s.id = sequence_ids().back() + 1;
    s.name = name.empty() ? sequence_title(id) + " copy" : name;
    std::map<int, int> ids;
    s.tracks = *src;
    for (Track &t : s.tracks) {
        t.id = next_id_++;
        for (Clip &c : t.clips) {
            const int n = next_id_++;
            ids[c.id] = n;
            c.id = n;
        }
    }
    for (Track &t : s.tracks)
        for (Clip &c : t.clips) {
            c.link = c.link && ids.count(c.link) ? ids[c.link] : 0;
            c.pair = c.pair && ids.count(c.pair) ? ids[c.pair] : 0;
        }
    if (id == sequence_id) {
        s.markers = markers;
        s.in_point = in_point;
        s.out_point = out_point;
    } else {
        for (const Sequence &o : sequences)
            if (o.id == id) {
                s.markers = o.markers;
                s.in_point = o.in_point;
                s.out_point = o.out_point;
            }
    }
    sequences.push_back(std::move(s));
    touch();
    return sequences.back().id;
}

bool Project::open_sequence(int id) {
    if (id == sequence_id)
        return true;
    auto it = std::find_if(sequences.begin(), sequences.end(), [&](const Sequence &s) { return s.id == id; });
    if (it == sequences.end())
        return false;
    Sequence cur;
    cur.id = sequence_id;
    cur.name = sequence_name;
    cur.tracks = std::move(tracks);
    cur.markers = std::move(markers);
    cur.in_point = in_point;
    cur.out_point = out_point;
    Sequence next = std::move(*it);
    *it = std::move(cur);
    std::sort(sequences.begin(), sequences.end(), [](const Sequence &a, const Sequence &b) { return a.id < b.id; });
    sequence_id = next.id;
    sequence_name = next.name;
    tracks = std::move(next.tracks);
    markers = std::move(next.markers);
    in_point = next.in_point;
    out_point = next.out_point;
    touch();
    return true;
}

bool Project::rename_sequence(int id, const std::string &name) {
    if (name.empty())
        return false;
    if (id == sequence_id) {
        sequence_name = name;
        touch();
        return true;
    }
    for (Sequence &s : sequences)
        if (s.id == id) {
            s.name = name;
            touch();
            return true;
        }
    return false;
}

bool Project::sequence_used(int id) const {
    for (int other : sequence_ids())
        if (other != id)
            if (const auto *tr = tracks_of_sequence(*this, other))
                for (const Track &t : *tr)
                    for (const Clip &c : t.clips)
                        if (sequence_of(c.path) == id)
                            return true;
    return false;
}

bool Project::delete_sequence(int id) {
    if (id == sequence_id || sequence_used(id))
        return false;
    auto it = std::find_if(sequences.begin(), sequences.end(), [&](const Sequence &s) { return s.id == id; });
    if (it == sequences.end())
        return false;
    sequences.erase(it);
    touch();
    return true;
}

Project Project::with_sequence_open(int id) const {
    Project q = *this;
    q.open_sequence(id);
    return q;
}

bool Project::sequence_contains(int outer, int inner) const {
    std::set<int> seen;
    std::vector<int> todo{outer};
    while (!todo.empty()) {
        const int s = todo.back();
        todo.pop_back();
        if (!seen.insert(s).second)
            continue;
        if (const auto *tr = tracks_of_sequence(*this, s))
            for (const Track &t : *tr)
                for (const Clip &c : t.clips)
                    if (const int n = sequence_of(c.path)) {
                        if (n == inner)
                            return true;
                        todo.push_back(n);
                    }
    }
    return false;
}

int Project::nest_sequence(int id, int vtrack, int atrack, Micros at) {
    if (id == sequence_id || !tracks_of_sequence(*this, id) || sequence_contains(id, sequence_id))
        return 0;
    const Micros len = sequence_duration(id);
    if (len <= 0)
        return 0;
    Clip c;
    c.kind = ClipKind::Media;
    c.path = sequence_path(id);
    c.name = sequence_title(id);
    c.in = 0;
    c.out = len;
    // source_length starts at the inner duration so an untrimmed nest can
    // keep following later edits; a user trim makes out != source_length.
    c.source_length = len;
    return three_point(c, vtrack, atrack, at, false);
}

int Project::nest_clips(const std::vector<int> &sel, const std::string &name) {
    std::set<int> ids;
    for (int id : sel)
        if (const Clip *c = clip(id); c && editable(id)) {
            ids.insert(id);
            if (c->link && editable(c->link))
                ids.insert(c->link);
        }
    if (ids.empty())
        return 0;
    Micros from = INT64_MAX, to = 0;
    for (int id : ids) {
        from = std::min(from, clip(id)->start);
        to = std::max(to, clip(id)->end());
    }
    Project t = *this;
    Sequence s;
    s.id = t.sequence_ids().back() + 1;
    s.name = name.empty() ? "Nested " + std::to_string(s.id) : name;
    int vt = 0, at = 0;
    for (Track &tr : t.tracks) {
        Track nt;
        bool any = false;
        for (const Clip &c : tr.clips)
            any |= ids.count(c.id) > 0;
        if (!any)
            continue;
        nt = tr;
        nt.clips.clear();
        nt.id = t.next_id_++;
        nt.locked = false;
        for (const Clip &c : tr.clips)
            if (ids.count(c.id)) {
                Clip m = c;
                m.start -= from;
                if (m.link && !ids.count(m.link)) {
                    if (Clip *partner = t.clip(m.link))
                        partner->link = 0;
                    m.link = 0;
                }
                nt.clips.push_back(m);
            }
        tr.clips.erase(std::remove_if(tr.clips.begin(), tr.clips.end(), [&](const Clip &c) { return ids.count(c.id) > 0; }),
                       tr.clips.end());
        if (tr.picture() && !tr.captions && !vt)
            vt = tr.id;
        if (tr.kind == TrackKind::Audio && !at)
            at = tr.id;
        s.tracks.push_back(std::move(nt));
    }
    const bool sound = at != 0;
    t.sequences.push_back(s);
    Clip c;
    c.kind = ClipKind::Media;
    c.path = sequence_path(s.id);
    c.name = s.name;
    c.in = 0;
    c.out = to - from;
    c.source_length = to - from;
    c.start = from;
    int vid = 0, aid = 0;
    if (vt && !(vid = t.add_clip(vt, c)))
        return 0;
    if (sound && !(aid = t.add_clip(at, c)))
        return 0;
    if (vid && aid)
        t.link(vid, aid);
    if (!t.validate().empty())
        return 0;
    t.touch();
    *this = std::move(t);
    return s.id;
}

// Review-1 V1: one time format on screen. Everything the window shows uses
// the transport's HH:MM:SS:FF timecode (the old m:ss.ff read like hundredths
// next to the ruler's seconds).
std::string format_time(Micros t, double fps) { return format_timecode(t, fps); }

std::string format_timecode(Micros t, double fps) {
    if (t < 0)
        t = 0;
    const long long total_frames = (long long)std::floor(double(t) / kSecond * fps + 1e-6);
    const int ifps = std::max(1, int(std::lround(fps)));
    const long long secs = total_frames / ifps;
    const int frames = int(total_frames % ifps);
    char buf[48];
    std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld:%02d", secs / 3600, (secs / 60) % 60, secs % 60, frames);
    return buf;
}

}  // namespace lve
