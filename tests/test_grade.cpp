// SPDX-License-Identifier: GPL-3.0-or-later
// PW1 (LUTs: clip, track, adjustment layer, output) and PW2 (primary grade):
// known pixels through the real compositor, 8- and 10-bit, plus the .lve
// round trip and backward compatibility.

#include "../src/engine/analyzer.hpp"
#include "../src/engine/colour.hpp"
#include "../src/engine/grade.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>
#include <ctime>
#include <utime.h>
#include <cstdlib>
#include <set>

using namespace lve;

namespace {

std::string dir;
constexpr int W = 320, H = 180;

bool near(int a, int b, int tol) { return std::abs(a - b) <= tol; }

// Full-range 709 file: four grey bands 64/128/191/230 (top half) and a
// pure red (bottom half, Y'CbCr for 709 full range red 255,0,0).
std::string make_source() {
    const std::string f = dir + "/src.mkv";
    const ColourTags full709{AVCOL_SPC_BT709, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    const int v[4] = {64, 128, 191, 230};
    tu::write_video(f, W, H, AV_PIX_FMT_YUV444P, full709, 30, [&](AVFrame *fr, int) {
        for (int y = 0; y < fr->height; ++y)
            for (int x = 0; x < fr->width; ++x) {
                const std::ptrdiff_t o0 = std::ptrdiff_t(y) * fr->linesize[0] + x;
                const std::ptrdiff_t o1 = std::ptrdiff_t(y) * fr->linesize[1] + x;
                if (y < fr->height / 2) {
                    fr->data[0][o0] = std::uint8_t(v[x * 4 / fr->width]);
                    fr->data[1][o1] = 128;
                    fr->data[2][o1] = 128;
                } else {
                    fr->data[0][o0] = 54;   // 0.2126 * 255
                    fr->data[1][o1] = 99;   // 128 - 0.1146 * 255
                    fr->data[2][o1] = 255;  // 128 + 0.5 * 255 (clipped)
                }
            }
    });
    return f;
}

void band(const AVFrame *f, int i, int &r, int &g, int &b) { tu::rgba_at(f, i * f->width / 4 + f->width / 8, f->height / 4, r, g, b); }

FramePtr render(const Project &p, int depth = 8, const std::string &out_lut = "") {
    CompositorOptions co;
    co.out_format = AV_PIX_FMT_RGBA;
    co.depth = depth;
    co.output_lut = out_lut;
    Compositor c(p, co);
    return c.render(kSecond / 2);
}

void expect_grey(const AVFrame *f, const int want[4], int tol, const char *what) {
    for (int i = 0; i < 4; ++i) {
        int r, g, b;
        band(f, i, r, g, b);
        const bool ok = near(r, want[i], tol) && near(g, want[i], tol) && near(b, want[i], tol);
        if (!ok)
            std::fprintf(stderr, "%s band %d: got %d %d %d, want %d\n", what, i, r, g, b, want[i]);
        CHECK(ok);
    }
}

Clip &first_clip(Project &p) { return p.tracks.front().clips.front(); }

}  // namespace

int main() {
    dir = tu::make_tmp("lve-grade-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string src = make_source();
    const int ramp[4] = {64, 128, 191, 230};
    const int inv[4] = {191, 127, 64, 25};

    // An inverting 3D LUT, at a plain path and at one with a space, comma,
    // colon, quote and brackets (graph escaping).
    const std::string invert = dir + "/invert.cube";
    CHECK(write_cube(invert, 17, [](double v[3]) {
        for (int i = 0; i < 3; ++i)
            v[i] = 1.0 - v[i];
    }));
    const std::string odd = dir + "/my lut, v1: 'final' [a].cube";
    CHECK(write_cube(odd, 17, [](double v[3]) {
        for (int i = 0; i < 3; ++i)
            v[i] = 1.0 - v[i];
    }));
    // A 1D LUT: squares each channel.
    const std::string one_d = dir + "/square1d.cube";
    {
        FILE *fp = std::fopen(one_d.c_str(), "w");
        std::fprintf(fp, "TITLE \"square\"\nLUT_1D_SIZE 256\n");
        for (int i = 0; i < 256; ++i) {
            const double x = i / 255.0;
            std::fprintf(fp, "%.6f %.6f %.6f\n", x * x, x * x, x * x);
        }
        std::fclose(fp);
    }

    // 0. Parser and maths.
    {
        Lut3D l;
        std::string err;
        CHECK(load_cube(invert, l, &err) && l.size == 17);
        double in[3] = {0.25, 0.5, 0.75}, out[3];
        l.apply(in, out);
        CHECK(std::fabs(out[0] - 0.75) < 1e-4 && std::fabs(out[2] - 0.25) < 1e-4);
        Lut3D l1;
        CHECK(load_cube(one_d, l1, &err) && l1.size1 == 256);
        const std::string bad = dir + "/bad.cube";
        FILE *fp = std::fopen(bad.c_str(), "w");
        std::fprintf(fp, "LUT_3D_SIZE 2\n0 0 0\n1 1\n");
        std::fclose(fp);
        Lut3D lb;
        CHECK(!load_cube(bad, lb, &err) && !err.empty());
        CHECK(std::fabs(curve_eval({}, 0.3) - 0.3) < 1e-9);
        CHECK(std::fabs(curve_eval({{0.5, 0.6}}, 0.5) - 0.6) < 1e-9);
        Grade id;
        CHECK(id.identity() && grade_filter(id, AV_PIX_FMT_YUV420P).empty());
        double v[3] = {0.2, 0.4, 0.6};
        grade_rgb(id, nullptr, v);
        CHECK(std::fabs(v[0] - 0.2) < 1e-9 && std::fabs(v[2] - 0.6) < 1e-9);
        Grade sat0;
        sat0.saturation = 0;
        double red[3] = {1, 0, 0};
        grade_rgb(sat0, nullptr, red);
        CHECK(std::fabs(red[0] - red[1]) < 1e-6 && std::fabs(red[1] - red[2]) < 1e-6);
    }

    // 1. No grade: the ramp is untouched.
    {
        Project p = tu::one_clip_project(src, W, H);
        FramePtr f = render(p);
        expect_grey(f.get(), ramp, 1, "no grade");
    }
    // 2. Clip LUT (inverting): exact inverse. Then the odd file name.
    for (const std::string &lut : {invert, odd}) {
        Project p = tu::one_clip_project(src, W, H);
        first_clip(p).grade.lut = lut;
        FramePtr f = render(p);
        expect_grey(f.get(), inv, 2, lut == invert ? "clip LUT" : "clip LUT (odd path)");
    }
    // 3. LUT mix 0.5 lands half way (grey stays near 128 for every band).
    {
        Project p = tu::one_clip_project(src, W, H);
        first_clip(p).grade.lut = invert;
        first_clip(p).grade.lut_mix = 0.5;
        FramePtr f = render(p);
        const int half[4] = {128, 128, 128, 128};
        expect_grey(f.get(), half, 2, "LUT mix 0.5");
    }
    // 4. 1D LUT.
    {
        Project p = tu::one_clip_project(src, W, H);
        first_clip(p).grade.lut = one_d;
        FramePtr f = render(p);
        const int sq[4] = {16, 64, 143, 207};
        // 8-bit limited-range working space: a step of 255/219 at the input
        // doubles on the steep part of x^2.
        expect_grey(f.get(), sq, 3, "1D LUT");
    }
    // 5. Saturation 0 makes the red grey; gain master lifts the ramp's top.
    {
        Project p = tu::one_clip_project(src, W, H);
        first_clip(p).grade.saturation = 0;
        FramePtr f = render(p);
        int r, g, b;
        tu::rgba_at(f.get(), W / 2, H * 3 / 4, r, g, b);
        CHECK(near(r, g, 2) && near(g, b, 2) && r > 30 && r < 120);
        expect_grey(f.get(), ramp, 2, "saturation 0 on greys");
    }
    {
        Project p = tu::one_clip_project(src, W, H);
        first_clip(p).grade.gain[3] = 0.2;
        FramePtr f = render(p);
        int r, g, b;
        band(f.get(), 1, r, g, b);
        CHECK(r > 140 && near(r, g, 1) && near(g, b, 1));
        // Warm temperature: red up, blue down on a grey.
        first_clip(p).grade = Grade();
        first_clip(p).grade.temperature = 50;
        f = render(p);
        band(f.get(), 1, r, g, b);
        CHECK(r > b + 8);
        // Disabled grade: nothing.
        first_clip(p).grade.enabled = false;
        f = render(p);
        expect_grey(f.get(), ramp, 1, "disabled grade");
        // A curve that maps 0.5 -> 0.75 moves the 128 band up.
        first_clip(p).grade = Grade();
        first_clip(p).grade.curves[0] = {{0.5, 0.75}};
        f = render(p);
        band(f.get(), 1, r, g, b);
        CHECK(near(r, 191, 3) && near(g, 191, 3));
    }
    // 6. A missing LUT is left out; the picture stays.
    {
        Project p = tu::one_clip_project(src, W, H);
        first_clip(p).grade.lut = dir + "/missing.cube";
        FramePtr f = render(p);
        CHECK(f != nullptr);
        if (f)
            expect_grey(f.get(), ramp, 1, "missing LUT");
    }
    // 7. Track LUT.
    {
        Project p = tu::one_clip_project(src, W, H);
        p.tracks.front().lut = invert;
        FramePtr f = render(p);
        expect_grey(f.get(), inv, 2, "track LUT");
    }
    // 8. Adjustment layer on a track above: grades what is under it, only
    //    while it is on the timeline.
    {
        Project p = tu::one_clip_project(src, W, H);
        const int ov = p.add_track(TrackKind::Overlay, "Adjust");
        Clip a;
        a.kind = ClipKind::Adjust;
        a.name = "Adjustment";
        a.in = 0;
        a.out = kSecond / 4;
        a.start = kSecond / 4;
        a.grade.lut = invert;
        p.add_clip(ov, a);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_RGBA;
        Compositor c(p, co);
        FramePtr f = c.render(kSecond / 8);
        expect_grey(f.get(), ramp, 1, "before adjustment layer");
        f = c.render(kSecond * 3 / 8);
        expect_grey(f.get(), inv, 2, "under adjustment layer");
        f = c.render(kSecond * 3 / 4);
        expect_grey(f.get(), ramp, 1, "after adjustment layer");
    }
    // 9. Output LUT (and export uses the project's).
    {
        Project p = tu::one_clip_project(src, W, H);
        FramePtr f = render(p, 8, invert);
        expect_grey(f.get(), inv, 2, "output LUT");
    }
    // 10. 10-bit: the LUT keeps 10-bit precision (gbrp16): YUV out, no 8-bit
    //     steps. Identity LUT on a 10-bit ramp keeps its codes.
    {
        const std::string ident = dir + "/ident.cube";
        CHECK(write_cube(ident, 33, [](double *) {}));
        const std::string f10 = dir + "/ramp10.mkv";
        const ColourTags tv709{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
        tu::write_video(f10, 1024, 64, AV_PIX_FMT_YUV444P10LE, tv709, 30, [&](AVFrame *fr, int) {
            tu::fill_plane(fr, 1, 512);
            tu::fill_plane(fr, 2, 512);
            for (int y = 0; y < fr->height; ++y)
                for (int x = 0; x < fr->width; ++x)
                    reinterpret_cast<std::uint16_t *>(fr->data[0] + std::ptrdiff_t(y) * fr->linesize[0])[x] =
                        std::uint16_t(64 + x * 876 / 1024);
        });
        Project p = tu::one_clip_project(f10, 1024, 64);
        p.precision = 10;
        first_clip(p).grade.lut = ident;
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV444P10LE;
        co.depth = 10;
        co.chroma = 444;
        Compositor c(p, co);
        FramePtr f = c.render(kSecond / 2);
        std::set<int> codes;
        int worst = 0;
        for (int x = 0; x < 1024; ++x) {
            const int s = tu::sample_at(f.get(), 0, x, 32);
            codes.insert(s);
            worst = std::max(worst, std::abs(s - (64 + x * 876 / 1024)));
        }
        std::fprintf(stderr, "10-bit through LUT: %zu codes, worst error %d\n", codes.size(), worst);
        CHECK(codes.size() > 700);
        CHECK(worst <= 3);
    }
    // 11. .lve round trip; old projects stay old.
    {
        Project p = tu::one_clip_project(src, W, H);
        CHECK(project_format_needed(p) < 3);
        Clip &c = first_clip(p);
        c.grade.lut = odd;
        c.grade.lut_mix = 0.7;
        c.grade.lift[0] = 0.1;
        c.grade.gamma[3] = -0.2;
        c.grade.gain[1] = 0.3;
        c.grade.temperature = 12;
        c.grade.tint = -5;
        c.grade.contrast = 1.2;
        c.grade.saturation = 0.8;
        c.grade.curves[0] = {{0.25, 0.2}, {0.75, 0.8}};
        c.grade.curves[2] = {{0.5, 0.55}};
        p.tracks.front().lut = invert;
        p.output_lut = invert;
        const int ov = p.add_track(TrackKind::Overlay, "Adjust");
        Clip a;
        a.kind = ClipKind::Adjust;
        a.in = 0;
        a.out = kSecond / 2;
        a.grade.saturation = 0.5;
        p.add_clip(ov, a);
        CHECK(project_format_needed(p) == 3);
        const std::string path = dir + "/graded.lve";
        std::string err;
        CHECK(save_project(p, path, &err));
        Project q;
        CHECK(load_project(path, q, &err));
        CHECK(q.output_lut == invert);
        CHECK(!q.tracks.empty() && q.tracks.front().lut == invert);
        const Clip *qc = q.tracks.empty() || q.tracks.front().clips.empty() ? nullptr : &q.tracks.front().clips.front();
        CHECK(qc && qc->grade == c.grade);
        bool adj = false;
        for (const auto &t : q.tracks)
            for (const auto &x : t.clips)
                if (x.kind == ClipKind::Adjust && std::fabs(x.grade.saturation - 0.5) < 1e-9)
                    adj = true;
        CHECK(adj);
    }

    // Review-1 M3: the LUT cache keeps the most recent few, and anything
    // still held stays valid.
    {
        std::shared_ptr<const Lut3D> first;
        for (int i = 0; i < 12; ++i) {
            const std::string f = dir + "/lru" + std::to_string(i) + ".cube";
            CHECK(write_cube(f, 2, [i](double v[3]) { v[0] = v[1] = v[2] = i / 20.0; }));
            auto l = cached_cube(f);
            CHECK(l != nullptr);
            if (i == 0)
                first = l;
            CHECK(cube_cache_entries() <= kCubeCacheSize);
        }
        CHECK(cube_cache_entries() == kCubeCacheSize);
        CHECK(first && first->size == 2);  // evicted from the cache, still usable
        // Recently used ones stay: lru11 again is the same object.
        auto a1 = cached_cube(dir + "/lru11.cube");
        auto a2 = cached_cube(dir + "/lru11.cube");
        CHECK(a1 && a1 == a2);
    }
    // ...and the disk cache drops what hasn't been used in 30 days.
    {
        const std::string pd = cache_dir("peaks");
        const std::string old_f = pd + "/old.peaks", new_f = pd + "/new.peaks";
        for (const auto &f : {old_f, new_f}) {
            FILE *fp = std::fopen(f.c_str(), "w");
            std::fputs("x", fp);
            std::fclose(fp);
        }
        struct utimbuf ut;
        ut.actime = ut.modtime = std::time(nullptr) - 40 * 24 * 3600;
        CHECK(::utime(old_f.c_str(), &ut) == 0);
        CHECK(prune_cache(30) == 1);
        CHECK(!g_file_test(old_f.c_str(), G_FILE_TEST_EXISTS));
        CHECK(g_file_test(new_f.c_str(), G_FILE_TEST_EXISTS));
    }

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
