// SPDX-License-Identifier: GPL-3.0-or-later
// FW4: the 10-bit pipeline. A 10-bit luma ramp with one code value per
// column must survive the compositor and export without being flattened to
// 8 bits, including a layer with changing opacity (the alpha path) and
// 4:2:2 masters.

#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <set>

using namespace lve;

namespace {

constexpr int W = 880, H = 32;

void ramp(AVFrame *f, int) {
    tu::fill_plane(f, 1, 512);
    tu::fill_plane(f, 2, 512);
    for (int y = 0; y < f->height; ++y) {
        auto *row = reinterpret_cast<std::uint16_t *>(f->data[0] + std::ptrdiff_t(y) * f->linesize[0]);
        for (int x = 0; x < f->width; ++x)
            row[x] = std::uint16_t(64 + x);
    }
}

// Distinct luma codes along the middle row, as 10-bit values.
std::set<int> levels(const AVFrame *f) {
    std::set<int> s;
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(AVPixelFormat(f->format));
    for (int x = 0; x < f->width; ++x) {
        int v = tu::sample_at(f, 0, x, f->height / 2);
        if (d->comp[0].depth == 8)
            v <<= 2;
        s.insert(v);
    }
    return s;
}

}  // namespace

int main() {
    const std::string dir = tu::make_tmp("lve-10bit-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string src = dir + "/ramp10.mkv";
    const ColourTags tv709{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    tu::write_video(src, W, H, AV_PIX_FMT_YUV420P10LE, tv709, 30, ramp);
    Project p = tu::one_clip_project(src, W, H);

    // 10-bit working space: every code value is kept exactly.
    {
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P10LE;
        co.depth = 10;
        Compositor c(p, co);
        FramePtr f = c.render(kSecond / 2);
        int exact = 0;
        for (int x = 0; x < W; ++x)
            exact += tu::sample_at(f.get(), 0, x, H / 2) == 64 + x;
        std::fprintf(stderr, "10-bit: %d of %d codes exact, %zu levels\n", exact, W, levels(f.get()).size());
        CHECK(exact == W);
    }
    // The 8-bit working space flattens it (this is what master did to every
    // 10-bit file): at most 220 levels.
    {
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P10LE;
        co.depth = 8;
        Compositor c(p, co);
        FramePtr f = c.render(kSecond / 2);
        std::fprintf(stderr, "8-bit: %zu levels\n", levels(f.get()).size());
        CHECK(levels(f.get()).size() <= 224);
    }
    // A layer with changing opacity (fade) over black keeps 10 bits: at 50 %
    // the ramp covers ~438 codes, more than an 8-bit alpha path could give.
    {
        Project q = p;
        Clip &c = q.tracks[0].clips[0];
        c.keys["opacity"] = {Key{0, 0.0}, Key{kSecond, 1.0}};
        q.touch();
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P10LE;
        co.depth = 10;
        Compositor comp(q, co);
        FramePtr f = comp.render(kSecond / 2);
        const auto lv = levels(f.get());
        std::fprintf(stderr, "10-bit with opacity: %zu levels\n", lv.size());
        CHECK(lv.size() > 400);
    }
    // 4:2:2 10-bit working space (ProRes / DNxHR masters).
    {
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV422P10LE;
        co.depth = 10;
        co.chroma = 422;
        Compositor c(p, co);
        FramePtr f = c.render(kSecond / 2);
        CHECK(f->format == AV_PIX_FMT_YUV422P10LE);
        CHECK(levels(f.get()).size() == std::size_t(W));
    }
    // Export: a 10-bit format forces the 10-bit working space even in an
    // 8-bit project, and the file holds every code value.
    {
        ExportSettings s;
        s.path = dir + "/out10.mkv";
        s.audio = false;
        s.video_codec = "ffv1";
        s.pix_fmt = "yuv420p10le";
        int depth = 0, chroma = 0;
        export_working_space(p, s, depth, chroma);
        CHECK(depth == 10 && chroma == 420);
        ExportResult r = export_project(p, s);
        CHECK(r.ok);
        VideoSource vs(s.path);
        CHECK(vs.pix_fmt() == AV_PIX_FMT_YUV420P10LE);
        const AVFrame *f = vs.frame_at(kSecond / 2);
        CHECK(f && levels(f).size() == std::size_t(W));
    }
    // A 10-bit project exports an 8-bit file through the 10-bit working
    // space (dithered down once, at the end) without breaking.
    {
        Project q = p;
        q.precision = 10;
        ExportSettings s;
        s.path = dir + "/out8.mkv";
        s.audio = false;
        s.video_codec = "ffv1";
        ExportResult r = export_project(q, s);
        CHECK(r.ok);
    }
    // The precision is saved; an 8-bit project still writes format 1/2 so
    // older versions open it.
    {
        Project q = p;
        CHECK(project_format_needed(q) < 3);
        q.precision = 10;
        CHECK(project_format_needed(q) == 3);
        Project back;
        std::string err;
        CHECK(project_from_xml(project_to_xml(q, dir), dir, back, &err));
        CHECK(back.precision == 10);
    }
    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
