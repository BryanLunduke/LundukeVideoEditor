// SPDX-License-Identifier: GPL-3.0-or-later
// Relinking missing media: the model, the bin entry, the clips' trims, and
// the compositor picking the file up again after it was offline.

#include "../src/engine/compositor.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cstdio>

using namespace lve;

int main() {
    const std::string dir = testmedia::temp_dir("lve-relink-XXXXXX");
    const std::string real = dir + "/moved.mp4";
    testmedia::make_video(real, 160, 90, 15, 30, [](int, int, int) { return 200; });
    const std::string gone = dir + "/old/name.mp4";

    Project p;
    p.width = 160;
    p.height = 90;
    const int v = p.add_track(TrackKind::Video, "Video 1");
    MediaItem m;
    m.path = gone;
    m.name = "name.mp4";
    m.duration = kSecond / 2;
    p.add_media(m);
    Clip c;
    c.path = gone;
    c.in = kSecond / 10;
    c.out = kSecond / 3;
    c.start = 0;
    c.source_length = kSecond / 2;
    const int id = p.add_clip(v, c);
    CHECK(id);
    auto missing = p.missing_media();
    CHECK(missing.size() == 1 && missing[0] == gone);

    CompositorOptions o;
    o.out_format = AV_PIX_FMT_YUV420P;
    Compositor comp(p, o);
    FramePtr f = comp.render(kSecond / 10);
    CHECK(testmedia::luma(f.get(), 10, 10, 40, 40) < 30);  // offline: black
    CHECK(comp.offline().count(gone) == 1);

    MediaItem found;
    std::string err;
    CHECK(probe_media(real, found, &err));
    CHECK(p.relink(gone, found) == 1);
    CHECK(p.clip(id)->path == real);
    CHECK(p.clip(id)->in == kSecond / 10 && p.clip(id)->out == kSecond / 3);  // trims kept
    CHECK(p.media.size() == 1 && p.media[0].path == real);
    CHECK(p.missing_media().empty());
    CHECK(!p.media_used(gone) && p.media_used(real));

    // Same compositor (the preview keeps its own): the clip is tried again.
    f = comp.render(kSecond / 10);
    CHECK(testmedia::luma(f.get(), 10, 10, 40, 40) > 150);

    // Remove from the bin: refused while used, allowed once unused.
    CHECK(!p.remove_media(real));
    CHECK(p.remove(id));
    CHECK(p.remove_media(real));
    CHECK(p.media.empty());

    g_remove(real.c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
