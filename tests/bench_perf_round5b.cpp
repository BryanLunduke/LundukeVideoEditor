// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 5B harness: grade drag, blur fill, preview denoise,
// NV12 upload path, audio mix throughput, decoder pool.
//
//   xvfb-run -a bench_perf_round5b

#include "../src/engine/analyzer.hpp"
#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/grade.hpp"
#include "../src/preview/preview_area.hpp"
#include "media_util.hpp"

#include <gtkmm.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <string>
#include <vector>

using namespace lve;
using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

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

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-5b-bench-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string grades = cache_dir("grades");

    const std::string vid = dir + "/clip.mp4";
    testmedia::make_video(vid, 640, 360, 30, 30, [](int n, int x, int y) { return 40 + (x + y + n) % 180; });

    {
        Project p;
        p.width = 640;
        p.height = 360;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.path = vid;
        c.in = 0;
        c.out = kSecond;
        c.source_length = kSecond;
        c.grade.contrast = 1.05;
        p.add_clip(v, c);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P;
        co.fast_scaling = true;
        co.preview = true;
        co.gpu_grade = true;
        co.scale = 0.5;
        Compositor comp(p, co);
        comp.render(0);
        const int cubes0 = count_cubes(grades);
        const int g0 = comp.graphs_built();
        const auto t0 = Clock::now();
        for (int i = 0; i < 20; ++i) {
            p.tracks.front().clips.front().grade.contrast = 1.05 + 0.02 * i;
            p.touch();
            FramePtr f = comp.render(kSecond / 10);
            (void)f;
        }
        std::printf("GRADE_DRAG ms_per_step=%.3f graphs_built=%d cube_writes=%d\n", ms(t0, Clock::now()) / 20.0,
                    comp.graphs_built() - g0, count_cubes(grades) - cubes0);
    }

    {
        const std::string port = dir + "/port.mp4";
        testmedia::make_video(port, 360, 640, 20, 30, [](int, int x, int y) { return 50 + (x * 3 + y) % 160; });
        Project p;
        p.width = 1280;
        p.height = 720;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.path = port;
        c.in = 0;
        c.out = kSecond / 2;
        c.source_length = kSecond / 2;
        c.effects.push_back(make_effect("blurfill"));
        p.add_clip(v, c);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P;
        co.fast_scaling = true;
        Compositor comp(p, co);
        comp.render(0);
        const auto t0 = Clock::now();
        const int n = 12;
        for (int i = 0; i < n; ++i)
            comp.render(Micros(i) * kSecond / 30);
        std::printf("BLURFILL ms_per_frame=%.3f\n", ms(t0, Clock::now()) / n);
    }

    {
        const std::string hd = dir + "/hd.mp4";
        testmedia::make_video(hd, 1280, 720, 20, 30, [](int n, int x, int y) { return 40 + (x + y + n) % 180; });
        Project p;
        p.width = 1280;
        p.height = 720;
        const int v = p.add_track(TrackKind::Video, "V1");
        Clip c;
        c.path = hd;
        c.in = 0;
        c.out = kSecond / 2;
        c.source_length = kSecond / 2;
        Effect d = make_effect("vdenoise");
        d.params["strength"] = 70;
        d.params["temporal"] = 60;
        c.effects.push_back(d);
        p.add_clip(v, c);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P;
        co.fast_scaling = true;
        co.preview = true;
        Compositor comp(p, co);
        comp.render(0);
        const auto t0 = Clock::now();
        const int n = 12;
        for (int i = 0; i < n; ++i)
            comp.render(Micros(i) * kSecond / 30);
        std::printf("DENOISE ms_per_frame=%.3f\n", ms(t0, Clock::now()) / n);
    }

    {
        Gtk::Window win;
        PreviewArea area;
        win.add(area);
        win.set_default_size(640, 360);
        win.show_all();
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        FramePtr nv = make_frame();
        nv->width = 1280;
        nv->height = 720;
        nv->format = AV_PIX_FMT_NV12;
        av_frame_get_buffer(nv.get(), 32);
        for (int y = 0; y < nv->height; ++y)
            std::memset(nv->data[0] + y * nv->linesize[0], 80, std::size_t(nv->width));
        for (int y = 0; y < nv->height / 2; ++y)
            std::memset(nv->data[1] + y * nv->linesize[1], 128, std::size_t(nv->width));
        area.show_frame(ref_frame(nv.get()));
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        const auto t0 = Clock::now();
        const int n = 30;
        for (int i = 0; i < n; ++i) {
            area.show_frame(ref_frame(nv.get()));
            while (Glib::MainContext::get_default()->iteration(false)) {
            }
        }
        std::printf("NV12_UPLOAD ms_per_frame=%.3f shaders=%d renderer=%s\n", ms(t0, Clock::now()) / n,
                    area.shaders_ok() ? 1 : 0, area.gl_renderer().c_str());

        FramePtr yuv = make_frame();
        yuv->width = 1280;
        yuv->height = 720;
        yuv->format = AV_PIX_FMT_YUV420P;
        av_frame_get_buffer(yuv.get(), 32);
        const auto t1 = Clock::now();
        for (int i = 0; i < n; ++i) {
            area.show_frame(ref_frame(yuv.get()));
            while (Glib::MainContext::get_default()->iteration(false)) {
            }
        }
        std::printf("YUV420_UPLOAD ms_per_frame=%.3f\n", ms(t1, Clock::now()) / n);
    }

    {
        const std::string tone = dir + "/tone.mp4";
        testmedia::make_video(tone, 160, 90, 90, 30, [](int, int, int) { return 80; }, 0, true);
        Project p;
        p.width = 160;
        p.height = 90;
        p.add_track(TrackKind::Video, "V1");
        const int a = p.add_track(TrackKind::Audio, "A1");
        Clip c;
        c.kind = ClipKind::Media;
        c.path = tone;
        c.in = 0;
        c.out = 3 * kSecond;
        c.source_length = 3 * kSecond;
        p.add_clip(a, c);
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        mix.seek(0);
        const int blocks = 3 * 48000 / 1024;
        const auto t0 = Clock::now();
        for (int i = 0; i < blocks; ++i)
            mix.next();
        const double sec = ms(t0, Clock::now()) / 1000.0;
        std::printf("AUDIO_MIX realtime=%.2fx blocks=%d direct=%d\n", 3.0 / std::max(1e-6, sec), blocks,
                    mix.direct_mix() ? 1 : 0);
    }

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
            c.source_length = 3 * kSecond;
            c.start = Micros(i) * kSecond / 4;
            p.add_clip(a, c);
        }
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        mix.seek(0);
        std::size_t peak = 0;
        const int blocks = int(p.duration() * 48000 / kSecond / 1024) + 2;
        for (int i = 0; i < blocks; ++i) {
            mix.next();
            peak = std::max(peak, mix.open_sources());
        }
        mix.seek(p.duration() - kSecond / 8);
        mix.next();
        std::printf("AUDIO_DECODERS peak=%zu end=%zu clips=32\n", peak, mix.open_sources());
    }

    std::printf("bench done\n");
    return 0;
}
