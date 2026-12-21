// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 5B: in-RAM 3D LUT preview grade, 1/4-res blur fill,
// preview denoise, direct audio mix parity, and decoder eviction.
#include "../src/engine/analyzer.hpp"
#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/grade.hpp"
#include "check.hpp"
#include "film_util.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <string>
#include <vector>

using namespace lve;

static int count_cubes(const std::string &dir) {
    int n = 0;
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() > 5 && name.compare(name.size() - 5, 5, ".cube") == 0)
                ++n;
        }
        closedir(d);
    }
    return n;
}

static double frame_mae_rgba(const AVFrame *a, const AVFrame *b) {
    double s = 0;
    int n = 0;
    for (int y = 0; y < a->height; ++y) {
        const std::uint8_t *pa = a->data[0] + std::ptrdiff_t(y) * a->linesize[0];
        const std::uint8_t *pb = b->data[0] + std::ptrdiff_t(y) * b->linesize[0];
        for (int x = 0; x < a->width; ++x)
            for (int c = 0; c < 3; ++c) {
                s += std::abs(int(pa[4 * x + c]) - int(pb[4 * x + c]));
                ++n;
            }
    }
    return n ? s / n : 0;
}

int main() {
    const std::string dir = tu::make_tmp("lve-perf5b-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string grades = cache_dir("grades");

    const std::string src = dir + "/src.mkv";
    const ColourTags full709{AVCOL_SPC_BT709, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    tu::write_video(src, 320, 180, AV_PIX_FMT_YUV444P, full709, 12, [&](AVFrame *fr, int) {
        for (int y = 0; y < fr->height; ++y)
            for (int x = 0; x < fr->width; ++x) {
                fr->data[0][y * fr->linesize[0] + x] = std::uint8_t(40 + (x + y) % 180);
                fr->data[1][y * fr->linesize[1] + x] = 128;
                fr->data[2][y * fr->linesize[2] + x] = 128;
            }
    });

    // RAM bake writes no .cube, and a grade drag does not rebuild the preview graph.
    {
        Project p = tu::one_clip_project(src, 320, 180);
        p.tracks.front().clips.front().grade.contrast = 1.1;
        CompositorOptions gpu;
        gpu.out_format = AV_PIX_FMT_RGBA;
        gpu.fast_scaling = true;
        gpu.preview = true;
        gpu.gpu_grade = true;
        Compositor preview(p, gpu);
        preview.render(kSecond / 4);
        CHECK(preview.preview_lut() != nullptr);
        const int cubes0 = count_cubes(grades);
        const int g0 = preview.graphs_built();
        for (int i = 0; i < 20; ++i) {
            p.tracks.front().clips.front().grade.contrast = 1.1 + 0.02 * i;
            p.touch();
            FramePtr f = preview.render(kSecond / 4);
            CHECK(f != nullptr);
            CHECK(preview.preview_lut() != nullptr);
        }
        CHECK(preview.graphs_built() == g0);
        CHECK(count_cubes(grades) == cubes0);

        // Preview (GPU path + CPU LUT) matches the export compositor.
        p.tracks.front().clips.front().grade.contrast = 1.25;
        p.tracks.front().clips.front().grade.saturation = 0.7;
        p.touch();
        CompositorOptions exp;
        exp.out_format = AV_PIX_FMT_RGBA;
        Compositor export_c(p, exp);
        FramePtr want = export_c.render(kSecond / 4);
        FramePtr got = preview.render(kSecond / 4);
        CHECK(preview.preview_lut() != nullptr);
        FramePtr graded = ref_frame(got.get());
        CHECK(apply_lut_frame(graded.get(), *preview.preview_lut()));
        const double mae = frame_mae_rgba(want.get(), graded.get());
        std::printf("preview vs export MAE %.3f\n", mae);
        CHECK(mae < 4.0);

        // zoom_live stays available with a grade on the GPU path.
        p.tracks.front().clips.front().keys["scale"] = {{0, 1.0}, {kSecond, 1.4}};
        p.touch();
        Compositor zc(p, gpu);
        const std::string desc = zc.describe(kSecond / 4);
        CHECK(desc.find("scale@z") != std::string::npos);
        CHECK(desc.find("lut3d") == std::string::npos);
    }

    // Adjustment layer folds into the preview LUT.
    {
        Project p = tu::one_clip_project(src, 320, 180);
        const int ov = p.add_track(TrackKind::Overlay, "Adjust");
        Clip a;
        a.kind = ClipKind::Adjust;
        a.in = 0;
        a.out = kSecond;
        a.grade.saturation = 0.0;
        p.add_clip(ov, a);
        CompositorOptions gpu;
        gpu.out_format = AV_PIX_FMT_RGBA;
        gpu.preview = true;
        gpu.gpu_grade = true;
        Compositor c(p, gpu);
        FramePtr f = c.render(kSecond / 4);
        CHECK(c.preview_lut() != nullptr);
        FramePtr graded = ref_frame(f.get());
        apply_lut_frame(graded.get(), *c.preview_lut());
        int r, g, b;
        tu::rgba_at(graded.get(), 160, 90, r, g, b);
        CHECK(std::abs(r - g) <= 3 && std::abs(g - b) <= 3);
    }

    // Blur fill graph blurs at 1/4 size.
    {
        const std::string port = dir + "/port.mp4";
        testmedia::make_video(port, 90, 160, 8, 30, [](int, int, int y) { return y < 20 ? 220 : 90; });
        Project p;
        p.width = 320;
        p.height = 180;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.path = port;
        c.in = 0;
        c.out = kSecond / 4;
        c.source_length = kSecond / 4;
        c.effects.push_back(make_effect("blurfill"));
        p.add_clip(v, c);
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        Compositor comp(p, o);
        const std::string d = comp.describe(0);
        CHECK(d.find("gblur=") != std::string::npos);
        CHECK(d.find("scale=80:44") != std::string::npos || d.find("scale=80:45") != std::string::npos ||
              d.find("scale=80:46") != std::string::npos);
        FramePtr f = comp.render(0);
        CHECK(testmedia::luma(f.get(), 2, 80, 8, 12) > 40);
    }

    // Preview denoise drops the temporal taps; export keeps them.
    {
        Effect d = make_effect("vdenoise");
        d.params["strength"] = 70;
        d.params["temporal"] = 60;
        const std::string exp = video_filter(d, 1.0, 320, 180, nullptr, false);
        const std::string pre = video_filter(d, 1.0, 320, 180, nullptr, true);
        CHECK(exp.find("hqdn3d=") != std::string::npos);
        CHECK(pre.find("hqdn3d=") != std::string::npos);
        CHECK(pre.find(":0.00:0.00") != std::string::npos || pre.find(":0.0:0.0") != std::string::npos);
        CHECK(exp.find(":0.00:0.00") == std::string::npos);
    }

    // Direct mix matches the amix graph within 1e-5, and FLTP export too.
    {
        const std::string tone = dir + "/tone.mp4";
        testmedia::make_video(tone, 160, 90, 45, 30, [](int, int, int) { return 80; }, 0, true);
        Project p;
        p.width = 160;
        p.height = 90;
        const int a1 = p.add_track(TrackKind::Audio, "A1");
        const int a2 = p.add_track(TrackKind::Audio, "A2");
        Clip c;
        c.kind = ClipKind::Media;
        c.path = tone;
        c.in = 0;
        c.out = kSecond;
        c.source_length = kSecond;
        c.volume = 0.8;
        c.pan = -0.3;
        p.add_clip(a1, c);
        c.volume = 0.5;
        c.pan = 0.4;
        p.add_clip(a2, c);

        setenv("LVE_AUDIO_GRAPH", "1", 1);
        AudioMixer graph(p, AV_SAMPLE_FMT_FLT, 1024);
        graph.seek(0);
        std::vector<float> ref;
        for (int i = 0; i < 20; ++i) {
            FramePtr f = graph.next();
            const float *d = reinterpret_cast<const float *>(f->data[0]);
            ref.insert(ref.end(), d, d + f->nb_samples * 2);
        }
        unsetenv("LVE_AUDIO_GRAPH");
        AudioMixer direct(p, AV_SAMPLE_FMT_FLT, 1024);
        CHECK(direct.direct_mix());
        direct.seek(0);
        double worst = 0;
        std::size_t k = 0;
        for (int i = 0; i < 20; ++i) {
            FramePtr f = direct.next();
            const float *d = reinterpret_cast<const float *>(f->data[0]);
            for (int s = 0; s < f->nb_samples * 2; ++s, ++k)
                worst = std::max(worst, std::fabs(double(d[s]) - double(ref[k])));
        }
        std::printf("audio mix worst %.8f\n", worst);
        CHECK(worst <= 1e-5);

        AudioMixer planar(p, AV_SAMPLE_FMT_FLTP, 1024);
        CHECK(planar.direct_mix());
        planar.seek(0);
        FramePtr pf = planar.next();
        CHECK(pf->format == AV_SAMPLE_FMT_FLTP);
    }

    // Playing across 32 clips keeps the decoder pool bounded.
    {
        const std::string tone = dir + "/tone.mp4";
        Project p;
        p.width = 160;
        p.height = 90;
        const int a = p.add_track(TrackKind::Audio, "A1");
        for (int i = 0; i < 32; ++i) {
            Clip c;
            c.kind = ClipKind::Media;
            c.path = tone;
            c.in = 0;
            c.out = kSecond / 4;
            c.source_length = kSecond;
            c.start = Micros(i) * kSecond / 4;
            p.add_clip(a, c);
        }
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        mix.seek(0);
        std::size_t peak = 0;
        const int blocks = int(p.duration() * 48000 / kSecond / 1024) + 4;
        for (int i = 0; i < blocks; ++i) {
            mix.next();
            peak = std::max(peak, mix.open_sources());
        }
        mix.seek(p.duration() - kSecond / 8);
        mix.next();
        std::printf("audio open_sources peak %zu end %zu\n", peak, mix.open_sources());
        CHECK(peak < 32);
        CHECK(mix.open_sources() < 32);
        CHECK(peak <= 16);
    }

    tu::rm_tree(dir);
    if (failures) {
        std::fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    return 0;
}
