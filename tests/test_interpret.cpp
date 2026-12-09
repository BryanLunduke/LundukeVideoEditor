// SPDX-License-Identifier: GPL-3.0-or-later
// FW2: "Interpret footage as..." overrides: colour space, range, frame rate
// and field order, saved with the project.

#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>

using namespace lve;

int main() {
    const std::string dir = tu::make_tmp("lve-interp-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    // A file with a full-range picture but no range tag (a typical screen
    // recorder): shown as limited, it is too contrasty; interpreted as
    // full it is right.
    const std::string f = dir + "/untagged-full.mkv";
    tu::write_video(f, 320, 180, AV_PIX_FMT_YUV420P,
                    ColourTags{AVCOL_SPC_BT709, AVCOL_RANGE_UNSPECIFIED, AVCOL_PRI_BT709, AVCOL_TRC_BT709}, 30,
                    [](AVFrame *fr, int) {
                        tu::fill_plane(fr, 0, 230);  // 90 % in full range
                        tu::fill_plane(fr, 1, 128);
                        tu::fill_plane(fr, 2, 128);
                    });
    Project p = tu::one_clip_project(f, 320, 180);
    auto centre = [&](const Project &q) {
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_RGBA;
        Compositor c(q, co);
        FramePtr fr = c.render(kSecond / 2);
        int r, g, b;
        tu::rgba_at(fr.get(), 160, 90, r, g, b);
        return r;
    };
    const int as_file = centre(p);
    p.tracks[0].clips[0].interp.range = 2;
    p.touch();
    const int as_full = centre(p);
    std::fprintf(stderr, "Y 230: as tagged %d, interpreted full %d\n", as_file, as_full);
    CHECK(as_file >= 247);              // limited: 230 is almost white (249)
    CHECK(std::abs(as_full - 230) <= 1);  // full: 90 % grey
    // Colour space: a BT.601 red file wrongly tagged BT.709, put right.
    const std::string r601 = dir + "/red-mistagged.mkv";
    tu::write_video(r601, 320, 180, AV_PIX_FMT_YUV420P,
                    ColourTags{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709}, 30,
                    [](AVFrame *fr, int) {
                        tu::fill_plane(fr, 0, 81);
                        tu::fill_plane(fr, 1, 90);
                        tu::fill_plane(fr, 2, 240);
                    });
    Project q = tu::one_clip_project(r601, 320, 180);
    q.tracks[0].clips[0].interp.space = 2;
    q.touch();
    {
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_RGBA;
        Compositor c(q, co);
        FramePtr fr = c.render(kSecond / 2);
        int r, g, b;
        tu::rgba_at(fr.get(), 160, 90, r, g, b);
        CHECK(r >= 252 && g <= 3 && b <= 3);
    }
    // Frame rate: a 60 fps clip interpreted as 24 fps plays at 40 %, frame
    // for frame, and back.
    {
        Project r;
        const int vt = r.add_track(TrackKind::Video, "V");
        const int at = r.add_track(TrackKind::Audio, "A");
        Clip v;
        v.path = f;
        v.out = 2 * kSecond;
        v.source_length = 2 * kSecond;
        const int vid = r.add_clip(vt, v);
        Clip a = v;
        const int aid = r.add_clip(at, a);
        r.link(vid, aid);
        CHECK(r.interpret_rate(vid, 24, 60));
        CHECK(std::fabs(r.clip(vid)->speed - 0.4) < 1e-9);
        CHECK(r.clip(vid)->duration() == 5 * kSecond);
        CHECK(r.clip(aid)->speed == r.clip(vid)->speed);
        CHECK(r.clip(vid)->interp.fps == 24);
        // Frame for frame: timeline frame n at 24 fps shows file frame n.
        for (int n : {1, 7, 30})
            CHECK(std::llabs(r.clip(vid)->source_time(r.clip(vid)->start + n * kSecond / 24) - n * kSecond / 60) <= 1);
        CHECK(r.interpret_rate(vid, 0, 60));
        CHECK(r.clip(vid)->speed == 1.0 && r.clip(vid)->interp.fps == 0);
        // 240 fps as 24 is 10 %: below the speed limit, refused, nothing changed.
        CHECK(!r.interpret_rate(vid, 24, 240));
        CHECK(r.clip(vid)->speed == 1.0);
    }
    // Saved and loaded; old files without it read as "auto".
    {
        Project s = p;
        s.tracks[0].clips[0].interp = Interpret{3, 2, 23.976, 2};
        CHECK(project_format_needed(s) == 3);
        Project back;
        std::string err;
        CHECK(project_from_xml(project_to_xml(s, dir), dir, back, &err));
        CHECK(back.tracks[0].clips[0].interp == (Interpret{3, 2, 23.976, 2}));
        Project plain = tu::one_clip_project(f, 320, 180);
        CHECK(project_format_needed(plain) < 3);
        CHECK(project_from_xml(project_to_xml(plain, dir), dir, back, &err));
        CHECK(!back.tracks[0].clips[0].interp.any());
    }
    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
