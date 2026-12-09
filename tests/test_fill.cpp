// SPDX-License-Identifier: GPL-3.0-or-later
// Fit vs Fill: a portrait clip in a landscape project. Fit shows all of it
// with bars at the sides; Fill covers the frame (no bars) and cuts the top
// and bottom evenly. Both survive a save and load; old files are Fit.

#include "../src/engine/compositor.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cstdio>

using namespace lve;

int main() {
    const std::string dir = testmedia::temp_dir("lve-fill-XXXXXX");
    const std::string path = dir + "/portrait.mp4";
    // 180x320 portrait: mid grey, with a bright band across the top 40 rows
    // and the bottom 40 rows.
    testmedia::make_video(path, 180, 320, 3, 30, [](int, int, int y) { return (y < 40 || y >= 280) ? 235 : 120; });

    Project p;
    p.width = 320;
    p.height = 180;
    const int v = p.add_track(TrackKind::Video, "Video 1");
    Clip c;
    c.path = path;
    c.in = 0;
    c.out = kSecond / 10;
    c.source_length = kSecond / 10;
    const int id = p.add_clip(v, c);
    CHECK(id);

    CompositorOptions o;
    o.out_format = AV_PIX_FMT_YUV420P;
    {
        Compositor comp(p, o);
        FramePtr f = comp.render(0);
        const double left = testmedia::luma(f.get(), 2, 60, 10, 60), mid = testmedia::luma(f.get(), 150, 80, 20, 20);
        std::printf("fit: left %.0f mid %.0f\n", left, mid);
        CHECK(left < 30);       // a bar
        CHECK(mid > 100 && mid < 140);
    }
    p.clip(id)->fill = true;
    p.touch();
    {
        Compositor comp(p, o);
        FramePtr f = comp.render(0);
        const double left = testmedia::luma(f.get(), 2, 60, 10, 60), top = testmedia::luma(f.get(), 150, 2, 20, 10),
                     bottom = testmedia::luma(f.get(), 150, 168, 20, 10);
        std::printf("fill: left %.0f top %.0f bottom %.0f\n", left, top, bottom);
        CHECK(left > 100);    // no bar
        // The bright bands (top and bottom 12.5 %) are cut off evenly.
        CHECK(top > 100 && top < 140);
        CHECK(bottom > 100 && bottom < 140);
        CHECK(f->width == 320 && f->height == 180);
    }
    // Fill on the export size too (a scale other than 1).
    o.scale = 0.5;
    {
        Compositor comp(p, o);
        FramePtr f = comp.render(0);
        CHECK(f->width == 160 && f->height == 90);
        CHECK(testmedia::luma(f.get(), 1, 30, 5, 30) > 100);
    }

    // Save and load.
    const std::string xml = project_to_xml(p, dir);
    CHECK(xml.find("fill=\"1\"") != std::string::npos);
    Project q;
    std::string err;
    CHECK(project_from_xml(xml, dir, q, &err));
    CHECK(q.clip(id) && q.clip(id)->fit && q.clip(id)->fill);
    // A file from before (no fill attribute) is Fit.
    std::string old = xml;
    old.replace(old.find(" fill=\"1\""), 9, "");
    Project r;
    CHECK(project_from_xml(old, dir, r, &err));
    CHECK(r.clip(id) && r.clip(id)->fit && !r.clip(id)->fill);

    g_remove(path.c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
