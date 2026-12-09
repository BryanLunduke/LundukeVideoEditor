// SPDX-License-Identifier: GPL-3.0-or-later
// FW11: frame-rate and interlace conform. Synthetic interlaced (top and
// bottom field first), progressive and 3:2-telecined files with a moving
// bar: detection, deinterlace (bwdif), inverse telecine (fieldmatch +
// decimate), frame blending and the optical-flow cache.

#include "../src/engine/conform.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>
#include <cstdlib>
#include <set>

using namespace lve;

namespace {

constexpr int W = 320, H = 240;

// A bar 24 px wide moving right at `speed` px per time unit, on black.
void bar_row(AVFrame *f, int y, double pos) {
    std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
    for (int x = 0; x < W; ++x)
        row[x] = std::fabs(x - std::fmod(pos, double(W))) < 12 ? 235 : 16;
}

void grey_chroma(AVFrame *f) {
    tu::fill_plane(f, 1, 128);
    tu::fill_plane(f, 2, 128);
}

// Interlaced: the two fields of a frame are 1/50 s apart. tff: the top
// field (even lines) is the earlier one.
void write_interlaced(const std::string &path, bool tff, int frames) {
    tu::write_video(path, W, H, AV_PIX_FMT_YUV420P, ColourTags{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709},
                    frames,
                    [tff](AVFrame *f, int n) {
                        for (int y = 0; y < H; ++y) {
                            const bool top = y % 2 == 0;
                            const int field = 2 * n + ((top == tff) ? 0 : 1);
                            bar_row(f, y, 10.0 * field);
                        }
                        grey_chroma(f);
                    },
                    "ffv1", AVRational{25, 1});
}

void write_progressive(const std::string &path, int frames, AVRational fps, double step) {
    tu::write_video(path, W, H, AV_PIX_FMT_YUV420P, ColourTags{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709},
                    frames,
                    [step](AVFrame *f, int n) {
                        for (int y = 0; y < H; ++y)
                            bar_row(f, y, step * n);
                        grey_chroma(f);
                    },
                    "ffv1", fps);
}

// 24p film telecined to 29.97i with 3:2 pulldown: film frames a b c d
// become (top, bottom) = (a,a) (a,b) (b,c) (c,c) (d,d).
void write_telecined(const std::string &path, int frames) {
    tu::write_video(path, W, H, AV_PIX_FMT_YUV420P, ColourTags{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709},
                    frames,
                    [](AVFrame *f, int n) {
                        static const int top[5] = {0, 0, 1, 2, 3}, bot[5] = {0, 1, 2, 2, 3};
                        const int cycle = n / 5, k = n % 5;
                        for (int y = 0; y < H; ++y) {
                            const int film = 4 * cycle + (y % 2 == 0 ? top[k] : bot[k]);
                            bar_row(f, y, 12.0 * film);
                        }
                        grey_chroma(f);
                    },
                    "ffv1", AVRational{30000, 1001});
}

// Combing: how much lines differ from the average of their neighbours
// (mean absolute, luma). A clean frame is near 0 away from edges.
double combing(const AVFrame *f) {
    double sum = 0;
    int n = 0;
    for (int y = 1; y + 1 < f->height; ++y) {
        const std::uint8_t *a = f->data[0] + std::ptrdiff_t(y - 1) * f->linesize[0];
        const std::uint8_t *b = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
        const std::uint8_t *c = f->data[0] + std::ptrdiff_t(y + 1) * f->linesize[0];
        for (int x = 0; x < f->width; ++x) {
            const double d = (double(a[x]) + c[x]) / 2 - b[x];
            sum += std::fabs(d) > 40 ? 1 : 0;  // count combed pixels
            ++n;
        }
    }
    return sum / n;
}

// Bar centre on a row.
double bar_x(const AVFrame *f, int y) {
    const std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
    double s = 0, m = 0;
    for (int x = 0; x < f->width; ++x)
        if (row[x] > 126) {
            s += x;
            m += 1;
        }
    return m > 0 ? s / m : -1;
}

}  // namespace

int main() {
    const std::string dir = tu::make_tmp("lve-conform-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);

    const std::string tff = dir + "/tff.mkv", bff = dir + "/bff.mkv", prog = dir + "/prog.mkv",
                      tele = dir + "/telecine.mkv", p25 = dir + "/p25.mkv";
    write_interlaced(tff, true, 60);
    write_interlaced(bff, false, 60);
    write_progressive(prog, 60, AVRational{25, 1}, 10);
    write_telecined(tele, 100);

    // Detection.
    {
        const ScanInfo a = detect_scan(tff), b = detect_scan(bff), c = detect_scan(prog), d = detect_scan(tele);
        std::printf("tff:  field %d (%s)  prog %d tff %d bff %d und %d rep %d/%d\n", a.field, scan_name(a.field),
                    a.progressive, a.tff, a.bff, a.undetermined, a.repeated, a.frames);
        std::printf("bff:  field %d (%s)  prog %d tff %d bff %d und %d rep %d/%d\n", b.field, scan_name(b.field),
                    b.progressive, b.tff, b.bff, b.undetermined, b.repeated, b.frames);
        std::printf("prog: field %d (%s)  prog %d tff %d bff %d und %d rep %d/%d\n", c.field, scan_name(c.field),
                    c.progressive, c.tff, c.bff, c.undetermined, c.repeated, c.frames);
        std::printf("tele: field %d (%s)  prog %d tff %d bff %d und %d rep %d/%d\n", d.field, scan_name(d.field),
                    d.progressive, d.tff, d.bff, d.undetermined, d.repeated, d.frames);
        CHECK(a.field == 2);
        CHECK(b.field == 3);
        CHECK(c.field == 1);
        CHECK(d.field == 4);
    }

    // Plans.
    {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = tff;
        CHECK(conform_plan(c, AV_FIELD_PROGRESSIVE, 25, 25).filters.empty());
        CHECK(conform_plan(c, AV_FIELD_TT, 25, 25).deinterlace);  // auto: the file says interlaced
        c.interp.field = 1;
        CHECK(conform_plan(c, AV_FIELD_TT, 25, 25).filters.empty());  // forced progressive
        c.interp.field = 3;
        CHECK(conform_plan(c, AV_FIELD_PROGRESSIVE, 25, 25).filters.find("parity=bff") != std::string::npos);
        c.interp.field = 0;
        c.interp.motion = 1;
        CHECK(conform_plan(c, 0, 25, 25).filters.empty());  // same rate: nothing to blend
        CHECK(conform_plan(c, 0, 25, 24).filters.find("framerate=fps=24") != std::string::npos);
        c.speed = 2.0;
        CHECK(conform_plan(c, 0, 25, 24).filters.find("framerate=fps=48") != std::string::npos);
        c.speed = 1.0;
        c.interp.motion = 2;
        const ConformPlan op = conform_plan(c, 0, 25, 24);
        CHECK(!op.cache.empty() && op.cache_filters.find("minterpolate") != std::string::npos);
        CHECK(op.filters.find("framerate") != std::string::npos);  // blends until the cache exists
    }

    // Deinterlace: the source combs on every frame, bwdif does not.
    {
        Clip c;
        c.kind = ClipKind::Media;
        c.interp.field = 2;
        const ConformPlan pl = conform_plan(c, 0, 25, 25);
        VideoSource raw(tff);
        ConformSource src(std::make_unique<VideoSource>(tff), pl.filters);
        double comb_raw = 0, comb_out = 0;
        for (int i = 5; i < 45; ++i) {
            const Micros t = Micros(i) * kSecond / 25;
            comb_raw += combing(raw.frame_at(t));
            const AVFrame *f = src.frame_at(t);
            CHECK(f && f->width == W && f->height == H);
            comb_out += combing(f);
        }
        std::printf("deinterlace: combing %.4f -> %.4f\n", comb_raw / 40, comb_out / 40);
        CHECK(comb_raw / 40 > 0.02);
        CHECK(comb_out / 40 < comb_raw / 40 / 5);
        CHECK(!src.failed());
        // Seeking back and jumping ahead give the same frames as playing.
        const AVFrame *a = src.frame_at(Micros(30) * kSecond / 25);
        const double xa = bar_x(a, 100);
        src.frame_at(Micros(5) * kSecond / 25);
        const double xb = bar_x(src.frame_at(Micros(30) * kSecond / 25), 100);
        std::printf("deinterlace: frame 30 bar at %.1f / %.1f after a seek\n", xa, xb);
        CHECK(std::fabs(xa - xb) < 0.5);
    }

    // Inverse telecine: clean film frames, 4 distinct in every 5.
    {
        Clip c;
        c.kind = ClipKind::Media;
        c.interp.field = 4;
        const ConformPlan pl = conform_plan(c, 0, 30000.0 / 1001, 24000.0 / 1001);
        CHECK(pl.ivtc);
        ConformSource src(std::make_unique<VideoSource>(tele), pl.filters);
        VideoSource raw(tele);
        double comb_raw = 0, comb_out = 0;
        std::set<int> positions;
        int n = 0;
        for (int i = 10; i < 80; ++i) {  // 100 video frames hold 80 film frames
            const Micros t = Micros(i) * kSecond * 1001 / 24000;  // film frame times
            const AVFrame *f = src.frame_at(t);
            if (!f)
                continue;
            comb_out += combing(f);
            comb_raw += combing(raw.frame_at(t));
            // Each film frame shows exactly once, in order (frame-exact).
            const double want = std::fmod(12.0 * i, double(W));
            if (want > 14 && want < W - 14 && std::fabs(bar_x(f, 100) - want) > 1.0)
                positions.insert(i);  // wrong frame
            if (std::getenv("LVE_TEST_VERBOSE"))
                std::printf("  film %d t=%lld pts=%lld bar %.1f\n", i, (long long)t, (long long)f->pts, bar_x(f, 100) / 12);
            ++n;
        }
        std::printf("ivtc: combing %.4f -> %.4f over %d film frames, %zu on the wrong film frame\n", comb_raw / n,
                    comb_out / n, n, positions.size());
        CHECK(n == 70);
        CHECK(comb_out / n < 0.002);
        CHECK(positions.empty());
    }

    // Blend: 25p in a 30 fps film. Nearest frame shows the bar at one of
    // the source positions; blend shows two half-bright bars between them.
    {
        write_progressive(p25, 50, AVRational{25, 1}, 6);
        Project p = tu::one_clip_project(p25, W, H, 2 * kSecond);
        auto mid_bright = [&](const Project &q, Micros t) {
            CompositorOptions co;
            co.out_format = AV_PIX_FMT_YUV420P;
            Compositor comp(q, co);
            FramePtr f = comp.render(t);
            int mid = 0;
            const std::uint8_t *row = f->data[0] + std::ptrdiff_t(100) * f->linesize[0];
            for (int x = 0; x < W; ++x)
                if (row[x] > 60 && row[x] < 190)
                    ++mid;
            return mid;
        };
        const Micros t = kSecond + kSecond / 30;  // between source frames 25 and 26
        const int nearest = mid_bright(p, t);
        p.tracks[0].clips[0].interp.motion = 1;
        p.touch();
        const int blended = mid_bright(p, t);
        std::printf("blend: half-bright pixels on a row %d -> %d\n", nearest, blended);
        CHECK(nearest <= 4);
        CHECK(blended >= 8);

        // Optical flow: rendered once, then used.
        p.tracks[0].clips[0].interp.motion = 2;
        p.touch();
        const Clip &cl = p.tracks[0].clips[0];
        const ConformPlan pl = conform_plan(cl, 0, 25, 30);
        CHECK(!g_file_test(pl.cache.c_str(), G_FILE_TEST_EXISTS));
        double last = -1;
        std::string err;
        const bool ok = render_conform_cache(p25, pl, [&](double v) { last = v; }, nullptr, &err);
        std::printf("optical flow cache: %s %s (progress %.2f)\n", ok ? "ok" : "FAILED", err.c_str(), last);
        CHECK(ok);
        CHECK(g_file_test(pl.cache.c_str(), G_FILE_TEST_EXISTS));
        CHECK(!g_file_test((pl.cache + ".partial.mov").c_str(), G_FILE_TEST_EXISTS));
        if (ok) {
            VideoSource cached(pl.cache);
            const AVRational r = cached.frame_rate();
            std::printf("optical flow cache: %d/%d fps, %s\n", r.num, r.den, av_get_pix_fmt_name(cached.pix_fmt()));
            CHECK(std::fabs(av_q2d(r) - 30) < 0.01);
            // The bar between two source positions: a sharp single bar
            // (motion compensated), not two half-bright ones.
            const AVFrame *f = cached.frame_at(t);
            CHECK(f != nullptr);
            int bright = 0;
            const std::uint16_t *row = reinterpret_cast<const std::uint16_t *>(f->data[0] + std::ptrdiff_t(100) * f->linesize[0]);
            for (int x = 0; x < W; ++x)
                if (row[x] > 700)
                    ++bright;
            std::printf("optical flow: %d bright pixels on a row (bar 24 wide)\n", bright);
            CHECK(bright >= 18 && bright <= 30);
            CHECK(mid_bright(p, t) <= 8);  // the compositor now reads the cache
        }
        // Export makes a missing optical-flow render first.
        tu::rm_tree(pl.cache);
        {
            ExportSettings s = preset_settings("ffv1");
            s.path = dir + "/of-export.mkv";
            s.width = W;
            s.height = H;
            s.audio = false;
            s.loudnorm = false;
            const ExportResult r = export_project(p, s);
            if (!r.ok)
                std::fprintf(stderr, "export: %s\n", r.error.c_str());
            CHECK(r.ok);
            CHECK(g_file_test(pl.cache.c_str(), G_FILE_TEST_EXISTS));
        }
        // Cancel leaves nothing.
        std::atomic<bool> stop{true};
        tu::rm_tree(pl.cache);
        CHECK(!render_conform_cache(p25, pl, nullptr, &stop, &err));
        CHECK(!g_file_test(pl.cache.c_str(), G_FILE_TEST_EXISTS));
        CHECK(!g_file_test((pl.cache + ".partial.mov").c_str(), G_FILE_TEST_EXISTS));
    }

    // The compositor deinterlaces a clip set to top field first.
    {
        Project p = tu::one_clip_project(tff, W, H, 2 * kSecond);
        p.fps_num = 25;
        auto comb_at = [&](const Project &q) {
            CompositorOptions co;
            co.out_format = AV_PIX_FMT_YUV420P;
            Compositor comp(q, co);
            double s = 0;
            for (int i = 10; i < 20; ++i)
                s += combing(comp.render(Micros(i) * kSecond / 25).get());
            return s / 10;
        };
        const double before = comb_at(p);
        p.tracks[0].clips[0].interp.field = 2;
        p.touch();
        const double after = comb_at(p);
        std::printf("compositor: combing %.4f -> %.4f\n", before, after);
        CHECK(after < before / 5);
    }

    // Saved with the project (format 3 only when used).
    {
        Project p = tu::one_clip_project(tele, W, H);
        p.tracks[0].clips[0].interp.field = 4;
        p.tracks[0].clips[0].interp.motion = 2;
        const std::string f = dir + "/p.lve";
        std::string err;
        CHECK(save_project(p, f, &err));
        Project q;
        CHECK(load_project(f, q, &err));
        CHECK(q.tracks[0].clips[0].interp.field == 4);
        CHECK(q.tracks[0].clips[0].interp.motion == 2);
    }

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
