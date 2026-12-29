// SPDX-License-Identifier: GPL-3.0-or-later
// 1.1.0-4: nested length sync, EDL limits, LUT bounds, local media paths,
// export source protection, shared cache lifetime, and save conflict checks.

#include "../src/editor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/frame_cache.hpp"
#include "../src/engine/grade.hpp"
#include "../src/engine/interchange.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/timeline.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace lve;

namespace {

std::string write_text(const std::string &path, const std::string &text) {
    std::ofstream out(path);
    out << text;
    return path;
}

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

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-qa1104-XXXXXX");

    // CRIT-1: lengthening a nested sequence beside another clip stays saveable
    // and does not move the neighbour.
    {
        Project p;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        const int aid = p.add_clip(v1, text_clip("A", 0, kSecond));
        const int bid = p.add_clip(v1, text_clip("B", kSecond, kSecond));
        const int sub = p.nest_clips({aid}, "Sub");
        CHECK(sub > 0);
        p.touch();
        CHECK(p.validate().empty());
        p.open_sequence(sub);
        const int sv1 = p.tracks[0].id;
        p.add_clip(sv1, text_clip("Extra", kSecond, kSecond));
        p.touch();
        CHECK(p.validate().empty());
        p.open_sequence(1);
        const Clip *nest = nullptr;
        const Clip *b = p.clip(bid);
        for (const auto &c : p.tracks[0].clips)
            if (sequence_of(c.path) == sub)
                nest = &c;
        CHECK(nest && b);
        CHECK(b && b->start == kSecond);
        CHECK(nest && nest->end() <= kSecond);
        std::string err;
        CHECK(save_project(p, dir + "/nested.lve", &err));

        // Shrinking the nested sequence also stays valid.
        p.open_sequence(sub);
        if (!p.tracks[0].clips.empty())
            p.remove(p.tracks[0].clips.back().id);
        p.touch();
        CHECK(p.validate().empty());
        CHECK(save_project(p, dir + "/nested-shrunk.lve", &err));
    }

    // H3: a huge EDL line is rejected without hanging, valid EDLs still parse.
    {
        Project p;
        EdlReport r;
        std::string huge(30000, 'A');
        CHECK(!import_edl(p, huge + "\n", dir, r));
        const std::string edl = "TITLE: T\n"
                                "001  AX       V     C        00:00:00:00 00:00:01:00 01:00:00:00 01:00:01:00\n"
                                "* FROM CLIP NAME: missing.mp4\n";
        CHECK(import_edl(p, edl, dir, r));
        CHECK(r.clips >= 1);
    }

    // H4: a looked-up frame stays readable after the cache drops it.
    {
        SharedFrameCache cache(1u << 20);
        FramePtr f = make_frame();
        f->format = AV_PIX_FMT_RGBA;
        f->width = 8;
        f->height = 8;
        CHECK(av_frame_get_buffer(f.get(), 32) >= 0);
        f->data[0][0] = 77;
        const void *owner = &cache;
        cache.store(owner, 0, 1000, f.get());
        FramePtr held = cache.lookup(owner, 0);
        CHECK(held && held->data[0][0] == 77);
        cache.drop(owner);
        CHECK(held && held->data[0][0] == 77);
        cache.store(owner, 0, 1000, f.get());
        held = cache.lookup(owner, 0);
        cache.clear();
        CHECK(held && held->data[0][0] == 77);
    }

    // M1: malformed .cube domains are rejected; apply clamps NaN.
    {
        const std::string bad = write_text(dir + "/bad.cube",
                                           "LUT_3D_SIZE 2\nDOMAIN_MIN 1 1 1\nDOMAIN_MAX 0 0 0\n"
                                           "0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n");
        Lut3D lut;
        std::string err;
        CHECK(!load_cube(bad, lut, &err));
        const std::string good = write_text(dir + "/good.cube",
                                            "LUT_3D_SIZE 2\n"
                                            "0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n");
        CHECK(load_cube(good, lut, &err));
        double in[3] = {NAN, 0.2, 0.3}, out[3] = {};
        lut.apply(in, out);
        CHECK(std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]));
        lut.apply_tetra(in, out);
        CHECK(std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]));
        double in2[3] = {0.25, 0.5, 0.75};
        double a[3] = {}, b[3] = {};
        lut.apply(in2, a);
        lut.apply_tetra(in2, b);
        CHECK(std::fabs(a[0] - b[0]) < 0.05);
    }

    // M2 / L1: exporting onto a source file is refused; % in the extension is escaped.
    {
        const std::string src = dir + "/source.mp4";
        testmedia::make_video(src, 64, 36, 10, 25, [](int, int x, int y) { return 40 + ((x + y) & 31); });
        Project p;
        p.width = 64;
        p.height = 36;
        p.fps_num = 25;
        MediaItem m;
        std::string err;
        CHECK(probe_media(src, m, &err));
        p.add_media(m);
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.kind = ClipKind::Media;
        c.path = src;
        c.in = 0;
        c.out = kSecond / 5;
        c.start = 0;
        c.source_length = m.duration;
        p.add_clip(vt, c);
        ExportSettings s;
        s.path = src;
        s.width = 64;
        s.height = 36;
        s.audio = false;
        const ExportResult r = export_project(p, s);
        CHECK(!r.ok);
        CHECK(r.error.find("overwrite") != std::string::npos);
        CHECK(g_file_test(src.c_str(), G_FILE_TEST_EXISTS));

        const std::string hard = dir + "/hard.mp4";
        CHECK(link(src.c_str(), hard.c_str()) == 0);
        s.path = hard;
        const ExportResult rh = export_project(p, s);
        CHECK(!rh.ok);

        const std::string linkp = dir + "/sym.mp4";
        CHECK(symlink(src.c_str(), linkp.c_str()) == 0);
        s.path = linkp;
        const ExportResult rs = export_project(p, s);
        CHECK(!rs.ok);

        CHECK(sequence_pattern("/tmp/clip.100%").find("%%") != std::string::npos);
    }

    // M3: protocol URLs are refused; a local file still probes.
    {
        CHECK(!local_media_path("http://127.0.0.1:9/x.mp4"));
        CHECK(!local_media_path("concat:a.mp4|b.mp4"));
        CHECK(!local_media_path("subfile,,start,0,end,1,,:x.mp4"));
        CHECK(local_media_path(dir + "/source.mp4"));
        MediaItem m;
        std::string err;
        CHECK(!probe_media("http://127.0.0.1:9/x.mp4", m, &err));
        CHECK(probe_media(dir + "/source.mp4", m, &err));
    }

    // M4: a second save after the file changed on disk is refused.
    {
        Editor ed;
        ed.reset();
        const std::string path = dir + "/shared.lve";
        std::string err;
        CHECK(ed.save(path, &err));
        Editor other;
        std::vector<std::string> missing;
        CHECK(other.load(path, &err, &missing, false));
        ed.edit("marker", [](Project &p) {
            p.add_marker(0, "one");
            return true;
        });
        CHECK(ed.save(path, &err));
        other.edit("marker", [](Project &p) {
            p.add_marker(kSecond, "two");
            return true;
        });
        CHECK(!other.save(path, &err));
        CHECK(err.find("changed on disk") != std::string::npos);
    }

    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("qa 1.1.0-4 checks passed\n");
    return 0;
}
