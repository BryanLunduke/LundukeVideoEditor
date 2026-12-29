// SPDX-License-Identifier: GPL-3.0-or-later
// 1.1.0-5: nested slow-motion caps, EDL numbers that used to throw, and
// export protection for clip / track LUTs.

#include "../src/engine/exporter.hpp"
#include "../src/engine/interchange.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/timeline.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace lve;

namespace {

Clip text_clip(const char *name, Micros start, Micros dur) {
    Clip c;
    c.kind = ClipKind::Text;
    c.name = name;
    c.text.text = name;
    c.in = 0;
    c.out = dur;
    c.start = start;
    return c;
}

std::string write_text(const std::string &path, const std::string &text) {
    std::ofstream out(path);
    out << text;
    return path;
}

const Clip *nest_on(const Project &p, int seq, TrackKind kind) {
    for (const Track &t : p.tracks) {
        if (t.kind != kind)
            continue;
        for (const Clip &c : t.clips)
            if (sequence_of(c.path) == seq)
                return &c;
    }
    return nullptr;
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-qa1105-XXXXXX");

    // F1: a neighbour-capped nest must not overlap at slow, fractional or
    // fast speeds, at common frame rates, or with a linked partner.
    {
        struct Fps {
            int n, d;
        } rates[] = {{24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {60, 1}};
        const double speeds[] = {0.25, 0.33, 0.37, 0.5, 0.75, 1.0, 1.5, 2.0, 4.0};
        int built = 0, overlaps = 0;
        for (const Fps &fps : rates) {
            for (double speed : speeds) {
                Project p;
                p.fps_num = fps.n;
                p.fps_den = fps.d;
                const int v1 = p.add_track(TrackKind::Video, "V1");
                const int a1 = p.add_track(TrackKind::Audio, "A1");
                const int inner = p.new_sequence("Inner");
                p.open_sequence(inner);
                p.add_clip(p.tracks[0].id, text_clip("A", 0, 2 * kSecond));
                p.open_sequence(1);
                const int nc = p.nest_sequence(inner, v1, a1, 0);
                CHECK(nc > 0);
                CHECK(p.set_speed(nc, speed));
                const Clip *nest = p.clip(nc);
                CHECK(nest);
                const Micros nest_end = nest ? nest->end() : 0;
                // Neighbour a few frames after the sped-up nest, and another
                // layout with the neighbour closer so growth is capped.
                for (int gap_frames : {2, 8, 24}) {
                    Project q = p;
                    const Micros nb_start = nest_end + q.frame_time(gap_frames);
                    Clip nb = text_clip("N", nb_start, kSecond);
                    const int nbid = q.add_clip(v1, nb);
                    Clip nba = text_clip("NA", nb_start, kSecond);
                    const int nbaid = q.add_clip(a1, nba);
                    CHECK(nbid && nbaid);
                    CHECK(q.validate().empty());
                    q.open_sequence(inner);
                    q.add_clip(q.tracks[0].id, text_clip("Extra", 2 * kSecond, 4 * kSecond));
                    q.open_sequence(1);
                    q.touch();
                    ++built;
                    if (!q.validate().empty()) {
                        ++overlaps;
                        std::fprintf(stderr, "overlap fps=%d/%d speed=%.2f gap=%d: %s\n", fps.n, fps.d, speed,
                                     gap_frames, q.validate().c_str());
                    }
                    const Clip *grown = nest_on(q, inner, TrackKind::Video);
                    const Clip *grown_a = nest_on(q, inner, TrackKind::Audio);
                    const Clip *neigh = q.clip(nbid);
                    const Clip *neigh_a = q.clip(nbaid);
                    CHECK(grown && neigh && grown->end() <= neigh->start);
                    CHECK(grown_a && neigh_a && grown_a->end() <= neigh_a->start);
                    CHECK(neigh && neigh->start == nb_start);
                    std::string err;
                    CHECK(save_project(q, dir + "/nest.lve", &err));
                    // Limited nests stay limited until the user trims them.
                    const Micros capped = grown ? grown->out : 0;
                    q.touch();
                    grown = nest_on(q, inner, TrackKind::Video);
                    CHECK(grown && grown->out == capped);
                }
            }
        }
        CHECK(built > 0);
        CHECK(overlaps == 0);

        // The layout from the recheck log: 23.976 fps, 0.25x, neighbour at
        // frame 198. The old cap overshot by 2 µs.
        {
            Project p;
            p.fps_num = 24000;
            p.fps_den = 1001;
            const int v1 = p.add_track(TrackKind::Video, "V1");
            const int a1 = p.add_track(TrackKind::Audio, "A1");
            const int inner = p.new_sequence("Inner");
            p.open_sequence(inner);
            p.add_clip(p.tracks[0].id, text_clip("A", 0, 2 * kSecond));
            p.open_sequence(1);
            const int nc = p.nest_sequence(inner, v1, a1, 0);
            CHECK(nc > 0);
            CHECK(p.set_speed(nc, 0.25));
            Clip nb = text_clip("N", p.frame_time(198), kSecond);
            const int nbid = p.add_clip(v1, nb);
            Clip nba = text_clip("NA", p.frame_time(198), kSecond);
            const int nbaid = p.add_clip(a1, nba);
            CHECK(nbid && nbaid);
            p.open_sequence(inner);
            p.add_clip(p.tracks[0].id, text_clip("Extra", 2 * kSecond, 4 * kSecond));
            p.open_sequence(1);
            p.touch();
            CHECK(p.validate().empty());
            CHECK(p.clip(nc) && p.clip(nbid) && p.clip(nc)->end() <= p.clip(nbid)->start);
            const Clip *na = nest_on(p, inner, TrackKind::Audio);
            CHECK(na && p.clip(nbaid) && na->end() <= p.clip(nbaid)->start);
            std::string err;
            CHECK(save_project(p, dir + "/nest-slow.lve", &err));
        }

        // Later clips still do not move when the nest grows into a gap that
        // is already large enough.
        {
            Project p;
            const int v1 = p.add_track(TrackKind::Video, "V1");
            const int inner = p.new_sequence("Inner");
            p.open_sequence(inner);
            p.add_clip(p.tracks[0].id, text_clip("A", 0, kSecond));
            p.open_sequence(1);
            const int nc = p.nest_sequence(inner, v1, 0, 0);
            CHECK(nc > 0);
            Clip nb = text_clip("N", 4 * kSecond, kSecond);
            const int nbid = p.add_clip(v1, nb);
            p.open_sequence(inner);
            p.add_clip(p.tracks[0].id, text_clip("Extra", kSecond, kSecond));
            p.open_sequence(1);
            p.touch();
            CHECK(p.validate().empty());
            CHECK(p.clip(nbid) && p.clip(nbid)->start == 4 * kSecond);
            CHECK(p.clip(nc) && p.clip(nc)->end() <= 4 * kSecond);
        }

        // Intentional uneven linked trims survive a later touch.
        {
            Project p;
            const int v1 = p.add_track(TrackKind::Video, "V1");
            const int a1 = p.add_track(TrackKind::Audio, "A1");
            const int vid = p.add_clip(v1, text_clip("V", 0, 2 * kSecond));
            const int aid = p.add_clip(a1, text_clip("A", 0, 2 * kSecond));
            CHECK(p.link(vid, aid));
            const int sub = p.nest_clips({vid}, "Split");
            CHECK(sub > 0);
            p.touch();
            const Clip *vn = nest_on(p, sub, TrackKind::Video);
            CHECK(vn);
            CHECK(p.trim_out(vn->id, kSecond, false, false));
            p.touch();
            vn = nest_on(p, sub, TrackKind::Video);
            const Clip *an = nest_on(p, sub, TrackKind::Audio);
            CHECK(vn && an && vn->duration() == kSecond && an->duration() == 2 * kSecond);
        }
    }

    // F2: huge EDL numbers must not throw; a normal EDL still imports.
    {
        Project p;
        EdlReport r;
        const std::string huge_event = "TITLE: Huge\nFCM: NON-DROP FRAME\n"
                                       "99999999999999999999 AX V C 00:00:00:00 00:00:02:00 00:00:00:00 00:00:02:00\n"
                                       "* FROM CLIP NAME: missing.mp4\n";
        const std::string huge_len = "TITLE: HugeLen\nFCM: NON-DROP FRAME\n"
                                     "001 AX V D 99999999999999999999999999 00:00:00:00 00:00:02:00 00:00:00:00 00:00:02:00\n"
                                     "* FROM CLIP NAME: missing.mp4\n";
        bool threw = false;
        try {
            CHECK(!import_edl(p, huge_event, dir, r));
            CHECK(!import_edl(p, huge_len, dir, r));
        } catch (...) {
            threw = true;
        }
        CHECK(!threw);
        const std::string edl = "TITLE: T\n"
                                "001  AX       V     C        00:00:00:00 00:00:01:00 01:00:00:00 01:00:01:00\n"
                                "* FROM CLIP NAME: missing.mp4\n";
        CHECK(import_edl(p, edl, dir, r));
        CHECK(r.clips >= 1);
        // A huge event beside a valid one still imports the valid cut.
        Project q;
        EdlReport r2;
        const std::string mixed = "TITLE: Mix\n"
                                  "99999999999999999999 AX V C 00:00:00:00 00:00:01:00 01:00:00:00 01:00:01:00\n"
                                  "* FROM CLIP NAME: missing.mp4\n"
                                  "001  AX       V     C        00:00:00:00 00:00:01:00 01:00:01:00 01:00:02:00\n"
                                  "* FROM CLIP NAME: missing.mp4\n";
        CHECK(import_edl(q, mixed, dir, r2));
        CHECK(r2.clips >= 1);
        // Same crafted files the GUI recheck imported.
        const std::string huge_event_file =
            "TITLE: Huge\nFCM: NON-DROP FRAME\n"
            "99999999999999999999 AX V C 00:00:00:00 00:00:02:00 00:00:00:00 00:00:02:00\n"
            "* FROM CLIP NAME: Studio A-roll.mp4\n";
        const std::string huge_len_file =
            "TITLE: HugeLen\nFCM: NON-DROP FRAME\n"
            "001 AX V D 99999999999999999999999999 00:00:00:00 00:00:02:00 00:00:00:00 00:00:02:00\n"
            "* FROM CLIP NAME: Studio A-roll.mp4\n";
        threw = false;
        try {
            CHECK(!import_edl(p, huge_event_file, dir, r));
            CHECK(!import_edl(p, huge_len_file, dir, r));
        } catch (...) {
            threw = true;
        }
        CHECK(!threw);
    }

    // F5: clip LUTs, track LUTs and nested-sequence LUTs are protected.
    {
        const std::string clip_lut = write_text(dir + "/clip.cube", "LUT_3D_SIZE 2\n");
        const std::string track_lut = write_text(dir + "/track.cube", "LUT_3D_SIZE 2\n");
        const std::string nested_lut = write_text(dir + "/nested.cube", "LUT_3D_SIZE 2\n");
        Project p;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        const int cid = p.add_clip(v1, text_clip("Pic", 0, kSecond));
        p.clip(cid)->grade.lut = clip_lut;
        p.track(v1)->lut = track_lut;
        const int inner = p.new_sequence("Inner");
        p.open_sequence(inner);
        const int iv = p.add_track(TrackKind::Video, "V1");
        const int ic = p.add_clip(iv, text_clip("In", 0, kSecond));
        p.clip(ic)->grade.lut = nested_lut;
        p.open_sequence(1);

        ExportSettings s;
        s.path = clip_lut;
        s.video = true;
        CHECK(export_media_conflict(p, s) == clip_lut);
        s.path = track_lut;
        CHECK(export_media_conflict(p, s) == track_lut);
        s.path = nested_lut;
        CHECK(export_media_conflict(p, s) == nested_lut);
        s.path = dir + "/out.mp4";
        CHECK(export_media_conflict(p, s).empty());
        // A destination whose own name contains %06d still probes frame 1.
        CHECK(sequence_frame_file(dir + "/shot%06d.png", 1) == dir + "/shot%06d_000001.png");
        CHECK(sequence_frame_file(dir + "/Desk Tour.png", 1) == dir + "/Desk Tour_000001.png");
    }

    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("qa 1.1.0-5 checks passed\n");
    return 0;
}
