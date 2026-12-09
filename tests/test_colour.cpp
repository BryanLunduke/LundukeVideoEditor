// SPDX-License-Identifier: GPL-3.0-or-later
// FW1: colour-correct import. Ramps and solid colours with known values and
// tags go through the real compositor (the preview's RGBA path and the
// export's YUV path); what comes out must be what a player shows.

#include "../src/engine/analyzer.hpp"
#include "../src/engine/colour.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cairo.h>

#include <cmath>
#include <cstdlib>

using namespace lve;

namespace {

std::string dir;
constexpr int W = 320, H = 180;

// Four vertical bands of luma values (chroma neutral).
void bands(AVFrame *f, const int vals[4]) {
    tu::fill_plane(f, 1, 128);
    tu::fill_plane(f, 2, 128);
    for (int y = 0; y < f->height; ++y)
        for (int x = 0; x < f->width; ++x)
            f->data[0][std::ptrdiff_t(y) * f->linesize[0] + x] = std::uint8_t(vals[x * 4 / f->width]);
}

FramePtr render_rgba(const std::string &path, int w = W, int h = H, std::function<std::string(const std::string &)> proxy = {}) {
    Project p = tu::one_clip_project(path, w, h);
    CompositorOptions co;
    co.out_format = AV_PIX_FMT_RGBA;
    co.proxy_for = proxy;
    Compositor c(p, co);
    return c.render(kSecond / 2);
}

bool near(int a, int b, int tol) { return std::abs(a - b) <= tol; }

void check_band(const AVFrame *f, int band, int want, int tol, const char *what) {
    int r, g, b;
    tu::rgba_at(f, band * f->width / 4 + f->width / 8, f->height / 2, r, g, b);
    if (!near(r, want, tol) || !near(g, want, tol) || !near(b, want, tol))
        std::fprintf(stderr, "%s band %d: got %d %d %d, want %d\n", what, band, r, g, b, want);
    CHECK(near(r, want, tol) && near(g, want, tol) && near(b, want, tol));
}

void solid_yuv(AVFrame *f, int y, int u, int v) {
    tu::fill_plane(f, 0, unsigned(y));
    tu::fill_plane(f, 1, unsigned(u));
    tu::fill_plane(f, 2, unsigned(v));
}

}  // namespace

int main() {
    dir = tu::make_tmp("lve-colour-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const ColourTags full709{AVCOL_SPC_BT709, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    const ColourTags tv709{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    const ColourTags tv601{AVCOL_SPC_SMPTE170M, AVCOL_RANGE_MPEG, AVCOL_PRI_SMPTE170M, AVCOL_TRC_SMPTE170M};

    // 1. Full-range ramp: 25 / 50 / 75 / 90 % must come out as 64 / 128 / 191 / 230
    //    (master gave 45 / 131 / 218 / 255: crushed and clipped).
    {
        const int v[4] = {64, 128, 191, 230};
        const std::string f = dir + "/full.mkv";
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P, full709, 30, [&](AVFrame *fr, int) { bands(fr, v); });
        FramePtr out = render_rgba(f);
        for (int i = 0; i < 4; ++i)
            check_band(out.get(), i, v[i], 1, "full-range ramp");
        // The JPEG-style pixel format (yuvj420p) with no tag is full range too.
        const std::string j = dir + "/fullj.mp4";
        tu::write_video(j, W, H, AV_PIX_FMT_YUVJ420P, ColourTags{AVCOL_SPC_BT709, AVCOL_RANGE_UNSPECIFIED, AVCOL_PRI_BT709, AVCOL_TRC_BT709}, 30,
                        [&](AVFrame *fr, int) { bands(fr, v); }, "libx264");
        FramePtr oj = render_rgba(j);
        for (int i = 0; i < 4; ++i)
            check_band(oj.get(), i, v[i], 1, "yuvj ramp");

        // The proxy of a full-range file converts exactly like the original.
        Analyzer an;
        MediaItem m;
        std::string err;
        CHECK(probe_media(f, m, &err));
        m.width = 1920;  // force a proxy for this small file
        m.height = 1080;
        an.add(m);
        CHECK(an.wait_idle(60000));
        const std::string px = an.proxy_for(f);
        CHECK(!px.empty());
        if (!px.empty()) {
            VideoSource ps(px);
            CHECK(is_full_range(resolve_colour(ps.colour(), ps.width(), ps.height(), ps.pix_fmt())));
            FramePtr op = render_rgba(f, W, H, [&](const std::string &) { return px; });
            for (int i = 0; i < 4; ++i)
                check_band(op.get(), i, v[i], 3, "full-range proxy");
        }
    }
    // 2. Limited-range ramp stays right: 25 / 50 / 90 % -> 64 / 128 / 230.
    {
        const int v[4] = {71, 126, 213, 213};
        const std::string f = dir + "/tv.mkv";
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P, tv709, 30, [&](AVFrame *fr, int) { bands(fr, v); });
        FramePtr out = render_rgba(f);
        check_band(out.get(), 0, 64, 1, "limited ramp");
        check_band(out.get(), 1, 128, 1, "limited ramp");
        check_band(out.get(), 2, 230, 1, "limited ramp");
    }
    // 3. Pure red tagged BT.601 must be R255 G0 B0 (master: R255 G23 B0).
    {
        const std::string f = dir + "/red601.mkv";
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P, tv601, 30, [&](AVFrame *fr, int) { solid_yuv(fr, 81, 90, 240); });
        FramePtr out = render_rgba(f);
        int r, g, b;
        tu::rgba_at(out.get(), W / 2, H / 2, r, g, b);
        std::fprintf(stderr, "601 red -> %d %d %d\n", r, g, b);
        CHECK(r >= 252 && g <= 3 && b <= 3);
        // Untagged SD (640x480) is guessed BT.601, as players do.
        const std::string u = dir + "/red-untagged-sd.mkv";
        tu::write_video(u, 640, 480, AV_PIX_FMT_YUV420P, ColourTags{}, 30, [&](AVFrame *fr, int) { solid_yuv(fr, 81, 90, 240); });
        FramePtr ou = render_rgba(u, 640, 480);
        tu::rgba_at(ou.get(), 320, 240, r, g, b);
        CHECK(r >= 252 && g <= 3 && b <= 3);
    }
    // 4. BT.709 red stays red.
    {
        const std::string f = dir + "/red709.mkv";
        // BT.709 limited red: Y 63, U 102, V 240.
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P, tv709, 30, [&](AVFrame *fr, int) { solid_yuv(fr, 63, 102, 240); });
        FramePtr out = render_rgba(f);
        int r, g, b;
        tu::rgba_at(out.get(), W / 2, H / 2, r, g, b);
        CHECK(r >= 252 && g <= 3 && b <= 3);
    }
    // 5. BT.2020 (SDR, 10-bit) mid grey stays neutral grey; 2020 green comes
    //    out clipped to 709 green, not a dull 709 decode of it.
    {
        const std::string f = dir + "/grey2020.mkv";
        const ColourTags t2020{AVCOL_SPC_BT2020_NCL, AVCOL_RANGE_MPEG, AVCOL_PRI_BT2020, AVCOL_TRC_BT2020_10};
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P10LE, t2020, 30, [&](AVFrame *fr, int) { solid_yuv(fr, 502, 512, 512); });
        FramePtr out = render_rgba(f);
        int r, g, b;
        tu::rgba_at(out.get(), W / 2, H / 2, r, g, b);
        CHECK(near(r, 128, 3) && near(g, 128, 3) && near(b, 128, 3));
    }
    // 6. HDR (PQ) is tone mapped, not shown as a washed-out log picture: a
    //    PQ grey near 100 nits lands in the SDR mid-to-upper tones.
    {
        const std::string f = dir + "/pq.mkv";
        const ColourTags pq{AVCOL_SPC_BT2020_NCL, AVCOL_RANGE_MPEG, AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084};
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P10LE, pq, 10, [&](AVFrame *fr, int) { solid_yuv(fr, 449, 512, 512); });
        FramePtr out = render_rgba(f);
        int r, g, b;
        tu::rgba_at(out.get(), W / 2, H / 2, r, g, b);
        std::fprintf(stderr, "PQ ~100 nit grey -> %d %d %d\n", r, g, b);
        CHECK(near(r, g, 3) && near(g, b, 3));
        CHECK(r > 100 && r < 240);
    }
    // 7. Stills and titles use the BT.709 matrix: a green PNG stays that green.
    {
        const std::string png = dir + "/green.png";
        cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 64, 64);
        cairo_t *cr = cairo_create(s);
        cairo_set_source_rgb(cr, 0x4c / 255.0, 0xaf / 255.0, 0x50 / 255.0);
        cairo_paint(cr);
        cairo_destroy(cr);
        cairo_surface_write_to_png(s, png.c_str());
        cairo_surface_destroy(s);
        Project p;
        p.width = W;
        p.height = H;
        const int t = p.add_track(TrackKind::Video, "V");
        Clip c;
        c.kind = ClipKind::Image;
        c.path = png;
        c.out = kSecond;
        c.fit = true;
        c.fill = true;
        p.add_clip(t, c);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_RGBA;
        Compositor comp(p, co);
        FramePtr out = comp.render(0);
        int r, g, b;
        tu::rgba_at(out.get(), W / 2, H / 2, r, g, b);
        std::fprintf(stderr, "green still -> %d %d %d (want 76 175 80)\n", r, g, b);
        CHECK(near(r, 0x4c, 3) && near(g, 0xaf, 3) && near(b, 0x50, 3));
    }
    // 8. Export of a full-range source: the file is tagged BT.709 limited and
    //    its values are limited range (50 % grey = Y 126).
    {
        const int v[4] = {128, 128, 128, 128};
        const std::string f = dir + "/full50.mkv";
        tu::write_video(f, W, H, AV_PIX_FMT_YUV420P, full709, 30, [&](AVFrame *fr, int) { bands(fr, v); });
        Project p = tu::one_clip_project(f, W, H);
        ExportSettings s;
        s.path = dir + "/out.mkv";
        s.audio = false;
        s.video_codec = "ffv1";
        ExportResult r = export_project(p, s);
        CHECK(r.ok);
        VideoSource vs(s.path);
        const ColourTags t = vs.colour();
        CHECK(t.matrix == AVCOL_SPC_BT709 && t.range == AVCOL_RANGE_MPEG);
        const AVFrame *fr = vs.frame_at(kSecond / 2);
        CHECK(fr && near(tu::sample_at(fr, 0, W / 2, H / 2), 126, 1));
    }
    // Labels for the inspector.
    CHECK(colour_label(resolve_colour(tv601, 720, 480, AV_PIX_FMT_YUV420P)).find("BT.601") == 0);
    CHECK(colour_label(resolve_colour(ColourTags{}, 1920, 1080, AV_PIX_FMT_YUVJ420P)).find("full") != std::string::npos);

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
