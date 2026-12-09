// SPDX-License-Identifier: GPL-3.0-or-later
// Camera rotation: a phone video stored sideways with a rotation flag comes
// out upright from the decoder, the probe, and the compositor.

#include "../src/engine/compositor.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cstdio>

using namespace lve;

int main() {
    const std::string dir = testmedia::temp_dir("lve-rot-XXXXXX");
    // Stored 320x180, a bright block in the stored top-left corner.
    auto paint = [](int, int x, int y) { return (x < 80 && y < 45) ? 235 : 16; };
    for (int rot : {0, 90, 180, 270}) {
        const std::string path = dir + "/r" + std::to_string(rot) + ".mp4";
        testmedia::make_video(path, 320, 180, 6, 30, paint, rot);
        VideoSource src(path);
        CHECK(src.rotation() == rot);
        const bool quarter = rot == 90 || rot == 270;
        CHECK(src.width() == (quarter ? 180 : 320));
        CHECK(src.height() == (quarter ? 320 : 180));
        const AVFrame *f = src.frame_at(0);
        CHECK(f && f->width == src.width() && f->height == src.height());
        if (!f)
            continue;
        // Where the stored top-left block ends up after a clockwise turn.
        const int W = f->width, H = f->height;
        double tl = testmedia::luma(f, 4, 4, 20, 20), tr = testmedia::luma(f, W - 24, 4, 20, 20),
               bl = testmedia::luma(f, 4, H - 24, 20, 20), br = testmedia::luma(f, W - 24, H - 24, 20, 20);
        std::printf("rot %d: %dx%d tl %.0f tr %.0f bl %.0f br %.0f\n", rot, W, H, tl, tr, bl, br);
        const double hi = 150;
        if (rot == 0)
            CHECK(tl > hi && tr < 60 && bl < 60 && br < 60);
        if (rot == 90)
            CHECK(tr > hi && tl < 60 && bl < 60 && br < 60);
        if (rot == 180)
            CHECK(br > hi && tl < 60 && tr < 60 && bl < 60);
        if (rot == 270)
            CHECK(bl > hi && tl < 60 && tr < 60 && br < 60);

        MediaItem m;
        std::string err;
        CHECK(probe_media(path, m, &err));
        CHECK(m.width == src.width() && m.height == src.height());
    }

    // Through the compositor: a portrait project, the clip full frame. The
    // picture fills it (no bars) and the block is top right.
    Project p;
    p.width = 180;
    p.height = 320;
    const int v = p.add_track(TrackKind::Video, "Video 1");
    Clip c;
    c.path = dir + "/r90.mp4";
    c.in = 0;
    c.out = kSecond / 5;
    c.source_length = kSecond / 5;
    CHECK(p.add_clip(v, c));
    Compositor comp(p, CompositorOptions{});
    FramePtr out = comp.render(0);
    CHECK(out && out->width == 180 && out->height == 320);
    if (out) {
        const double tr = testmedia::luma(out.get(), 180 - 24, 4, 20, 20);
        const double tl = testmedia::luma(out.get(), 4, 4, 20, 20);
        const double mid = testmedia::luma(out.get(), 60, 150, 40, 20);
        std::printf("composited: tr %.0f tl %.0f mid %.0f\n", tr, tl, mid);
        CHECK(tr > 150 && tl < 60);
    }
    for (int rot : {0, 90, 180, 270})
        g_remove((dir + "/r" + std::to_string(rot) + ".mp4").c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
