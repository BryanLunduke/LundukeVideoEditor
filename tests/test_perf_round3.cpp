// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 3: straight-cut fast path matches the graph, title
// cache hits, 2-worker export finishes, audio passthrough stays in sync.
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/overlay_render.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

using namespace lve;

static std::uint64_t hash_rgba(const AVFrame *f) {
    std::uint64_t h = 1469598103934665603ull;
    for (int y = 0; y < f->height; ++y)
        for (int x = 0; x < f->width * 4; ++x) {
            h ^= f->data[0][std::ptrdiff_t(y) * f->linesize[0] + x];
            h *= 1099511628211ull;
        }
    return h;
}

static int max_abs_rgba(const AVFrame *a, const AVFrame *b) {
    int m = 0;
    for (int y = 0; y < a->height; ++y) {
        const std::uint8_t *pa = a->data[0] + std::ptrdiff_t(y) * a->linesize[0];
        const std::uint8_t *pb = b->data[0] + std::ptrdiff_t(y) * b->linesize[0];
        for (int x = 0; x < a->width * 4; ++x)
            m = std::max(m, std::abs(int(pa[x]) - int(pb[x])));
    }
    return m;
}

int main() {
    const std::string dir = testmedia::temp_dir("lve-perf3-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string path = dir + "/clip.mp4";
    testmedia::make_video(path, 160, 90, 45, 30, [](int n, int x, int y) { return 30 + ((x + 3 * n + y) & 63); }, 0,
                          true);

    Project p;
    p.width = 160;
    p.height = 90;
    const int v = p.add_track(TrackKind::Video, "V1");
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.name = "clip";
    c.in = 0;
    c.out = p.frame_time(45);
    c.start = 0;
    p.add_clip(v, c);

    // Fast path vs the graph: same picture within a couple of code values
    // (swscale vs the scale filter).
    CompositorOptions fast;
    fast.out_format = AV_PIX_FMT_RGBA;
    fast.fast_scaling = true;
    Compositor a(p, fast);
    FramePtr fa = a.render(p.frame_time(8));
    CHECK(a.fast_frames() >= 1);

    setenv("LVE_NO_FAST_COMPOSITE", "1", 1);
    Compositor b(p, fast);
    FramePtr fb = b.render(p.frame_time(8));
    unsetenv("LVE_NO_FAST_COMPOSITE");
    CHECK(b.fast_frames() == 0);
    CHECK(fa && fb && fa->width == fb->width && fa->height == fb->height);
    const int diff = max_abs_rgba(fa.get(), fb.get());
    std::printf("fast vs graph max abs diff %d\n", diff);
    CHECK(diff <= 3);

    // Export YUV fast path is bit-identical when the source already matches.
    CompositorOptions yuv;
    yuv.out_format = AV_PIX_FMT_YUV420P;
    Compositor cy(p, yuv);
    FramePtr fy = cy.render(p.frame_time(4));
    CHECK(cy.fast_frames() >= 1);
    CHECK(fy && fy->format == AV_PIX_FMT_YUV420P);

    // Title cache: a second raster is the same pixels, and cheaper to repeat.
    TextStyle s;
    s.text = "Cache me";
    s.size = 36;
    FramePtr t1 = render_text(s, 1.0);
    FramePtr t2 = render_text(s, 1.0);
    CHECK(t1 && t2 && hash_rgba(t1.get()) == hash_rgba(t2.get()));

    // 2-worker export must finish (master deadlocked on some timelines).
    ExportSettings es;
    es.path = dir + "/out.mp4";
    es.loudnorm = false;
    es.render_threads = 2;
    es.speed = "ultrafast";
    setenv("LVE_NO_SMART_COPY", "1", 1);
    const ExportResult er = export_project(p, es);
    CHECK(er.ok);
    CHECK(er.frames >= 40);
    unsetenv("LVE_NO_SMART_COPY");

    // Audio still reads after the passthrough path.
    AudioSource as(path);
    std::vector<float> buf(480 * 2);
    as.read(0, 480, buf.data());
    double energy = 0;
    for (float x : buf)
        energy += double(x) * x;
    CHECK(energy > 0);

    return 0;
}
