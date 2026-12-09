// SPDX-License-Identifier: GPL-3.0-or-later
// FW5: EDL / FCPXML / OTIO export and EDL import.
// With an argument, the exported files are left in that directory (for
// tests/interchange_otio.py, which reads them back with OpenTimelineIO).

#include "../src/engine/interchange.hpp"
#include "../src/engine/media.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cstdio>
#include <fstream>

using namespace lve;

namespace {

void write_file(const std::string &path, const std::string &s) { std::ofstream(path, std::ios::binary) << s; }

bool contains(const std::string &s, const std::string &x) {
    if (s.find(x) != std::string::npos)
        return true;
    std::fprintf(stderr, "missing: %s\n", x.c_str());
    return false;
}

const Clip *clip_named(const Project &p, int track, const std::string &name, int nth = 0) {
    const Track *t = p.track(track);
    if (!t)
        return nullptr;
    for (const Clip &c : t->clips)
        if (c.name == name && nth-- == 0)
            return &c;
    return nullptr;
}

}  // namespace

int main(int argc, char **argv) {
    // Timecode.
    CHECK(frames_to_tc(0, 30) == "00:00:00:00");
    CHECK(frames_to_tc(30 * 3600 + 31, 30) == "01:00:01:01");
    CHECK(frames_to_tc(1800, 30, true) == "00:01:00;02");
    CHECK(frames_to_tc(17982, 30, true) == "00:10:00;00");
    CHECK(tc_to_frames("00:01:00;02", 30, true) == 1800);
    CHECK(tc_to_frames("01:00:00:00", 25, false) == 90000);
    bool round = true;
    for (long long f = 0; f < 200000; f += 7)
        round &= tc_to_frames(frames_to_tc(f, 30, true), 30, true) == f;
    CHECK(round);

    const std::string dir = tu::make_tmp("lve-xchg-XXXXXX");
    const std::string out = argc > 1 ? argv[1] : dir;
    // Real (tiny) media so the import can find and probe it.
    const std::string a = dir + "/Interview A.mkv", b = dir + "/Cutaway B.mkv";
    for (const std::string &f : {a, b})
        tu::write_video(f, 64, 36, AV_PIX_FMT_YUV420P, {}, 125, [](AVFrame *fr, int) {
            tu::fill_plane(fr, 0, 100);
            tu::fill_plane(fr, 1, 128);
            tu::fill_plane(fr, 2, 128);
        }, "ffv1", {25, 1});

    Project p;
    p.fps_num = 25;
    p.width = 1920;
    p.height = 1080;
    MediaItem ma, mb;
    CHECK(probe_media(a, ma, nullptr) && probe_media(b, mb, nullptr));
    p.add_media(ma);
    p.add_media(mb);
    const int v1 = p.add_track(TrackKind::Video, "Video 1");
    const int v2 = p.add_track(TrackKind::Video, "Video 2");
    const int ti = p.add_track(TrackKind::Overlay, "Titles");
    const int a1 = p.add_track(TrackKind::Audio, "Audio 1");
    auto clip = [&](const std::string &path, const std::string &name, Micros in, Micros out, Micros start) {
        Clip c;
        c.path = path;
        c.name = name;
        c.in = in;
        c.out = out;
        c.start = start;
        c.source_length = 5 * kSecond;
        return c;
    };
    const Micros F = kSecond / 25;
    // V1: A 1 s at 0.5 s (gap before), B 1 s straight after with a 10-frame
    // dissolve, A at 2x, then a 1 s freeze of B.
    const int c1 = p.add_clip(v1, clip(a, "Interview A.mkv", 10 * F, 35 * F, 12 * F + 10 * 0));
    const int c2 = p.add_clip(v1, clip(b, "Cutaway B.mkv", 5 * F, 30 * F, 37 * F));
    CHECK(p.set_transition(c2, 10 * F) == 10 * F);
    const int c3 = p.add_clip(v1, clip(a, "Interview A.mkv", 50 * F, 90 * F, 62 * F));
    CHECK(p.set_speed(c3, 2.0));
    Clip fz = clip(b, "Cutaway B.mkv", 20 * F, 21 * F, 82 * F);
    fz.hold = 25 * F;
    const int c4 = p.add_clip(v1, fz);
    CHECK(c1 && c2 && c3 && c4);
    // V2: B picture-in-picture; titles: a text clip (not carried); A1: the
    // sound of A under the first shot, at 50 %.
    p.add_clip(v2, clip(b, "Cutaway B.mkv", 0, 20 * F, 20 * F));
    Clip tx;
    tx.kind = ClipKind::Text;
    tx.text.text = "Lower third";
    tx.name = "Lower third";
    tx.out = 2 * kSecond;
    tx.start = 0;
    p.add_clip(ti, tx);
    Clip snd = clip(a, "Interview A.mkv", 10 * F, 35 * F, 12 * F);
    snd.volume = 0.5;
    const int s1 = p.add_clip(a1, snd);
    CHECK(p.link(c1, s1));
    p.add_marker(20 * F, "Good take");
    CHECK(p.validate().empty());

    // ---- EDL
    const std::string e1 = export_edl(p, v1, "Desk Tour", true);
    std::fprintf(stderr, "%s", e1.c_str());
    CHECK(contains(e1, "TITLE: Desk Tour"));
    CHECK(contains(e1, "001  AX       V     C        00:00:00:10 00:00:01:10 01:00:00:12 01:00:01:12"));
    CHECK(contains(e1, "002  AX       V     C        00:00:01:10 00:00:01:10 01:00:01:12 01:00:01:12"));
    CHECK(contains(e1, "002  AX       V     D    010 00:00:00:05 00:00:01:05 01:00:01:12 01:00:02:12"));
    CHECK(contains(e1, "* TO CLIP NAME: Cutaway B.mkv"));
    CHECK(contains(e1, "M2   AX       050.0                00:00:02:00"));
    CHECK(contains(e1, "M2   AX       000.0                00:00:00:20"));
    CHECK(contains(e1, "* SOURCE FILE: " + a));
    CHECK(contains(e1, "* LOC: 01:00:00:20 YELLOW  Good take"));
    CHECK(edl_tracks(p) == (std::vector<int>{v1, v2, a1}));
    const std::string ea = export_edl(p, a1, "Desk Tour", false);
    CHECK(contains(ea, "001  AX       AA    C"));
    CHECK(contains(export_edl(p, ti, "x", false), "* NOT CARRIED: title"));
    write_file(out + "/v1.edl", e1);
    write_file(out + "/a1.edl", ea);

    // Back in: same cuts, speed, freeze and dissolve.
    {
        Project q;
        q.fps_num = 25;
        EdlReport r;
        CHECK(import_edl(q, e1, dir, r));
        CHECK(r.clips == 4 && r.missing == 0 && r.tracks.size() == 1);
        const int t = r.tracks.empty() ? 0 : r.tracks[0];
        const Clip *x1 = clip_named(q, t, "Interview A.mkv"), *x2 = clip_named(q, t, "Cutaway B.mkv"),
                   *x3 = clip_named(q, t, "Interview A.mkv", 1), *x4 = clip_named(q, t, "Cutaway B.mkv", 1);
        CHECK(x1 && x1->start == 12 * F && x1->in == 10 * F && x1->out == 35 * F && x1->path == a);
        CHECK(x2 && x2->start == 37 * F && x2->in == 5 * F && x2->duration() == 25 * F && x2->transition == 10 * F);
        CHECK(x3 && x3->start == 62 * F && x3->speed == 2.0 && x3->in == 50 * F && x3->out == 90 * F);
        CHECK(x4 && x4->start == 82 * F && x4->hold == 25 * F && x4->in == 20 * F);
        CHECK(q.media_item(a) && q.media_item(b));
        CHECK(q.validate().empty());
    }

    // A hand-written (Resolve style) drop-frame EDL: black, a dissolve, a
    // file found by clip name next to the EDL, one that's missing, and
    // picture + sound events linked.
    {
        const std::string edl = "TITLE: Reel 1\r\nFCM: DROP FRAME\r\n\r\n"
                                "001  BL       V     C        00:00:00;00 00:00:01;00 01:00:00;00 01:00:01;00\r\n"
                                "002  A001     B     C        00:00:00;10 00:00:02;10 01:00:01;00 01:00:03;00\r\n"
                                "* FROM CLIP NAME: Interview A.mkv\r\n"
                                "003  A002     V     C        00:00:02;10 00:00:02;10 01:00:03;00 01:00:03;00\r\n"
                                "003  A003     V     D    015 00:00:01;00 00:00:03;00 01:00:03;00 01:00:05;00\r\n"
                                "* FROM CLIP NAME: Interview A.mkv\r\n"
                                "* TO CLIP NAME: Lost Card 7.mov\r\n"
                                "004  A004     V     C        00:00:00;00 00:00:01;00 01:00:05;00 01:00:06;00\r\n"
                                "M2   A004     059.9                00:00:00;00\r\n"
                                "* FROM CLIP NAME: Cutaway B.mkv\r\n";
        Project q;
        q.fps_num = 30000;
        q.fps_den = 1001;
        EdlReport r;
        CHECK(import_edl(q, edl, dir, r));
        std::fprintf(stderr, "resolve edl: clips %d missing %d skipped %d tracks %zu\n", r.clips, r.missing, r.skipped,
                     r.tracks.size());
        CHECK(r.clips == 3 && r.missing == 1 && r.skipped == 1 && r.tracks.size() == 2);
        int vt = 0, at = 0;
        for (int id : r.tracks)
            (q.track(id)->kind == TrackKind::Video ? vt : at) = id;
        const Clip *iv = clip_named(q, vt, "Interview A.mkv"), *ia = clip_named(q, at, "Interview A.mkv");
        CHECK(iv && ia && iv->link == ia->id && iv->start == q.frame_time(30) && iv->in == q.frame_time(10));
        const Clip *lost = clip_named(q, vt, "Lost Card 7.mov");
        CHECK(lost && lost->transition == q.frame_time(15) && lost->path == dir + "/Lost Card 7.mov");
        const Clip *fast = clip_named(q, vt, "Cutaway B.mkv");
        CHECK(fast && std::fabs(fast->speed - 2.0) < 0.01);
        CHECK(q.missing_media().size() == 1);
        CHECK(q.validate().empty());
        // Not an EDL: refused, nothing changed.
        const auto rev = q.revision();
        CHECK(!import_edl(q, "hello\nworld\n", dir, r) && !r.error.empty());
        CHECK(q.revision() == rev);
    }

    // ---- FCPXML
    const std::string fx = export_fcpxml(p, "Desk Tour");
    CHECK(contains(fx, "<fcpxml version=\"1.9\">"));
    CHECK(contains(fx, "frameDuration=\"1/25s\""));
    CHECK(contains(fx, "<spine lane=\"1\" offset=\"0s\" name=\"Video 1\">"));
    CHECK(contains(fx, "<spine lane=\"2\" offset=\"0s\" name=\"Video 2\">"));
    CHECK(contains(fx, "<spine lane=\"-1\" offset=\"0s\" name=\"Audio 1\">"));
    CHECK(contains(fx, "<gap name=\"Gap\" offset=\"0s\" start=\"0s\" duration=\"12/25s\"/>"));
    CHECK(contains(fx, "offset=\"12/25s\" start=\"2/5s\" duration=\"1s\" srcEnable=\"video\""));
    CHECK(contains(fx, "<transition name=\"Cross Dissolve\" offset=\"37/25s\" duration=\"2/5s\">"));
    CHECK(contains(fx, "<timept time=\"4/5s\" value=\"18/5s\" interp=\"linear\"/>"));
    CHECK(contains(fx, "<adjust-volume amount=\"-6.0206dB\"/>"));
    CHECK(contains(fx, "<marker start=\"4/5s\" duration=\"1/25s\" value=\"Good take\"/>"));
    CHECK(contains(fx, "src=\"file://" + dir + "/Interview%20A.mkv\""));
    CHECK(fx.find("Lower third") == std::string::npos);
    write_file(out + "/edit.fcpxml", fx);

    // ---- OTIO
    const std::string ot = export_otio(p, "Desk Tour");
    CHECK(contains(ot, "\"OTIO_SCHEMA\": \"Timeline.1\""));
    CHECK(contains(ot, "\"OTIO_SCHEMA\": \"Transition.1\", \"name\": \"Crossfade\""));
    CHECK(contains(ot, "\"time_scalar\": 2"));
    CHECK(contains(ot, "\"OTIO_SCHEMA\": \"FreezeFrame.1\""));
    CHECK(contains(ot, "\"kind\": \"Audio\""));
    write_file(out + "/edit.otio", ot);

    // ---- Nested sequences (fix 5). "Reel 1": A 0..20 (from 0), B 20..50
    // (from 10) over A's sound 0..50. The main sequence has it at 5 trimmed
    // 5 frames in, and again at 100 at 2x.
    {
        Project n;
        n.fps_num = 25;
        n.width = 1920;
        n.height = 1080;
        n.add_media(ma);
        n.add_media(mb);
        const int mv = n.add_track(TrackKind::Video, "Video 1");
        const int ma1 = n.add_track(TrackKind::Audio, "Audio 1");
        const int reel = n.new_sequence("Reel 1");
        CHECK(n.open_sequence(reel));
        const int rv = n.tracks[0].id, ra = n.tracks[1].id;
        CHECK(n.add_clip(rv, clip(a, "Interview A.mkv", 0, 20 * F, 0)));
        CHECK(n.add_clip(rv, clip(b, "Cutaway B.mkv", 10 * F, 40 * F, 20 * F)));
        CHECK(n.add_clip(ra, clip(a, "Interview A.mkv", 0, 50 * F, 0)));
        CHECK(n.open_sequence(1));
        const int n1 = n.nest_sequence(reel, mv, ma1, 0);
        CHECK(n1 > 0 && n.trim_in(n1, 5 * F));
        const int n2 = n.nest_sequence(reel, mv, ma1, 100 * F);
        CHECK(n2 > 0 && n.set_speed(n2, 2.0));
        CHECK(n.validate().empty());

        // EDL: the reel's own cuts, with their source timecode.
        const std::string ne = export_edl(n, mv, "Nested", false);
        std::fprintf(stderr, "%s", ne.c_str());
        CHECK(contains(ne, "001  AX       V     C        00:00:00:05 00:00:00:20 01:00:00:05 01:00:00:20"));
        CHECK(contains(ne, "002  AX       V     C        00:00:00:10 00:00:01:15 01:00:00:20 01:00:02:00"));
        CHECK(contains(ne, "003  AX       V     C        00:00:00:00 00:00:00:10 01:00:04:00 01:00:04:10"));
        CHECK(contains(ne, "M2   AX       050.0                00:00:00:00"));
        CHECK(contains(ne, "004  AX       V     C        00:00:00:10 00:00:01:00 01:00:04:10 01:00:05:00"));
        CHECK(contains(ne, "M2   AX       050.0                00:00:00:10"));
        CHECK(contains(ne, "* FROM SEQUENCE: Reel 1"));
        CHECK(contains(ne, "* SOURCE FILE: " + b));
        CHECK(ne.find("sequence:") == std::string::npos);
        const std::string na = export_edl(n, ma1, "Nested", false);
        CHECK(contains(na, "001  AX       AA    C        00:00:00:05 00:00:02:00 01:00:00:05 01:00:02:00"));
        write_file(out + "/nested-v1.edl", ne);

        // FCPXML: the reel is a compound clip (media + sequence), used twice.
        const std::string nf = export_fcpxml(n, "Nested");
        CHECK(contains(nf, "<media id=\"r4\" name=\"Reel 1\">"));
        CHECK(contains(nf, "<ref-clip ref=\"r4\" name=\"Reel 1\" offset=\"1/5s\" start=\"1/5s\" duration=\"9/5s\" srcEnable=\"video\">"));
        CHECK(contains(nf, "<ref-clip ref=\"r4\" name=\"Reel 1\" offset=\"4s\""));
        CHECK(nf.find("sequence:") == std::string::npos);
        CHECK(nf.find("<media id") < nf.find("<library>"));
        write_file(out + "/nested.fcpxml", nf);

        // OTIO: the reel is a Stack inside the track.
        const std::string no = export_otio(n, "Nested");
        CHECK(contains(no, "\"OTIO_SCHEMA\": \"Stack.1\", \"name\": \"Reel 1\""));
        CHECK(no.find("sequence:") == std::string::npos);
        write_file(out + "/nested.otio", no);
    }

    if (argc <= 1)
        tu::rm_tree(dir);
    else
        std::printf("%s\n", dir.c_str());  // media dir, for the script to remove
    if (failures)
        std::fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
