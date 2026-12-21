// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 3 harness: compositor, decode, titles, audio mix,
// 1080p export (single worker and automatic), and random/drag scrub.
//
//   bench_perf_round3 MEDIA_DIR [--length L] [--out FILE]
//
// MEDIA_DIR is the folder written by `lve-spike samples`.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/overlay_render.hpp"
#include "../src/engine/samples.hpp"
#include "../src/engine/timeline.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace lve;
using Clock = std::chrono::steady_clock;

namespace {

double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

struct Pct {
    double median = 0, p95 = 0, max = 0, mean = 0;
};
Pct pct(std::vector<double> v) {
    Pct p{};
    if (v.empty())
        return p;
    std::sort(v.begin(), v.end());
    p.median = v[v.size() / 2];
    p.p95 = v[std::min(v.size() - 1, std::size_t(v.size() * 0.95))];
    p.max = v.back();
    double s = 0;
    for (double x : v)
        s += x;
    p.mean = s / v.size();
    return p;
}

std::string opt(int argc, char **argv, const char *name, const std::string &def) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0)
            return argv[i + 1];
    return def;
}

Project simple_cut(const std::string &dir, double length) {
    const SampleFiles f = sample_files(dir);
    Project p;
    const int v1 = p.add_track(TrackKind::Video, "V1");
    const int a1 = p.add_track(TrackKind::Audio, "A1");
    const Micros half = Micros(std::llround(length * 0.5 * kSecond));
    const Micros full = Micros(std::llround(length * kSecond));
    auto media = [&](const std::string &path, const char *name, Micros in, Micros out, Micros start) {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = path;
        c.name = name;
        c.in = in;
        c.out = out;
        c.start = start;
        return c;
    };
    const int va = p.add_clip(v1, media(f.a, "A", 0, half, 0));
    const int aa = p.add_clip(a1, media(f.a, "A audio", 0, half, 0));
    const int vb = p.add_clip(v1, media(f.b, "B", 0, full - half, half));
    const int ab = p.add_clip(a1, media(f.b, "B audio", 0, full - half, half));
    p.link(va, aa);
    p.link(vb, ab);
    return p;
}

Project titled_cut(const std::string &dir, double length) {
    Project p = simple_cut(dir, length);
    const int t = p.add_track(TrackKind::Overlay, "Titles");
    Clip title;
    title.kind = ClipKind::Text;
    title.name = "Title";
    title.in = 0;
    title.out = Micros(std::llround(length * kSecond));
    title.start = 0;
    title.fit = false;
    title.xf.x = 80;
    title.xf.y = 800;
    title.text.text = "Lunduke Video Editor\nStatic title cache";
    p.add_clip(t, title);
    return p;
}

void line(FILE *out, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::fflush(stdout);
    if (out) {
        va_start(ap, fmt);
        std::vfprintf(out, fmt, ap);
        va_end(ap);
        std::fflush(out);
    }
}

void bench_composite(FILE *out, const char *name, const Project &p, double scale, AVPixelFormat fmt, int frames) {
    CompositorOptions co;
    co.scale = scale;
    co.out_format = fmt;
    co.fast_scaling = fmt == AV_PIX_FMT_RGBA;
    Compositor c(p, co);
    const int n = std::min(frames, int(std::llround(p.duration() / double(kSecond) * p.fps())));
    std::vector<double> times;
    times.reserve(std::size_t(n));
    const auto t0 = Clock::now();
    double decode = 0, graph = 0;
    for (int k = 0; k < n; ++k) {
        const auto a = Clock::now();
        FramePtr f = c.render(p.frame_time(k));
        times.push_back(ms(a, Clock::now()));
        decode += c.last_times().decode_ms;
        graph += c.last_times().graph_ms;
        (void)f;
    }
    const double secs = ms(t0, Clock::now()) / 1000.0;
    const Pct q = pct(times);
    line(out,
         "composite %-22s %4d frames  median %6.2f ms  p95 %6.2f ms  mean %6.2f ms  %6.1f fps  "
         "decode %.2f ms  graph %.2f ms  graphs %d\n",
         name, n, q.median, q.p95, q.mean, n / std::max(1e-9, secs), decode / n, graph / n, c.graphs_built());
}

void bench_scrub(FILE *out, const char *name, const Project &p, double scale, int jumps) {
    CompositorOptions co;
    co.scale = scale;
    co.fast_scaling = true;
    co.frame_cache_mb = 48;
    Compositor c(p, co);
    c.render(0);
    std::mt19937 rng(42);
    const double length = p.duration() / double(kSecond);
    std::uniform_real_distribution<double> pos(0, std::max(0.1, length - 0.1));
    std::vector<double> times;
    for (int i = 0; i < jumps; ++i) {
        const Micros t = Micros(pos(rng) * kSecond);
        const auto a = Clock::now();
        FramePtr f = c.render(t);
        times.push_back(ms(a, Clock::now()));
        (void)f;
    }
    const Pct q = pct(times);
    line(out, "scrub     %-22s %d jumps  median %6.1f ms  p95 %6.1f ms  max %6.1f ms\n", name, jumps, q.median, q.p95,
         q.max);
}

void bench_drag(FILE *out, const char *name, const Project &p, double scale) {
    CompositorOptions co;
    co.scale = scale;
    co.fast_scaling = true;
    co.frame_cache_mb = 48;
    Compositor c(p, co);
    Micros t = Micros(1.5 * kSecond);
    c.render(t);
    std::vector<double> times;
    for (int i = 0; i < 40; ++i) {
        t += (i / 10) % 2 ? -Micros(0.2 * kSecond) : Micros(0.25 * kSecond);
        t = std::clamp<Micros>(t, 0, std::max<Micros>(0, p.duration() - p.frame_time(1)));
        const auto a = Clock::now();
        FramePtr f = c.render(t);
        times.push_back(ms(a, Clock::now()));
        (void)f;
    }
    const Pct q = pct(times);
    line(out, "drag      %-22s 40 steps  median %6.1f ms  p95 %6.1f ms  max %6.1f ms\n", name, q.median, q.p95, q.max);
}

void bench_decode(FILE *out, const std::string &path, int frames) {
    VideoSource v(path, 1);
    std::vector<double> seq, seeks;
    const Micros step = kSecond / 30;
    const auto t0 = Clock::now();
    for (int k = 0; k < frames; ++k) {
        const auto a = Clock::now();
        v.frame_at(Micros(k) * step);
        seq.push_back(ms(a, Clock::now()));
    }
    const double seq_s = ms(t0, Clock::now()) / 1000.0;
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> at(0, std::max(0, frames - 1));
    for (int i = 0; i < 30; ++i) {
        const auto a = Clock::now();
        v.frame_at(Micros(at(rng)) * step);
        seeks.push_back(ms(a, Clock::now()));
    }
    const Pct qs = pct(seq), qk = pct(seeks);
    line(out,
         "decode    sequential %d frames  median %6.2f ms  %6.1f fps; random 30 seeks median %6.1f ms  p95 %6.1f ms\n",
         frames, qs.median, frames / std::max(1e-9, seq_s), qk.median, qk.p95);
}

void bench_titles(FILE *out) {
    TextStyle s;
    s.text = "Lunduke Video Editor\nStatic title cache";
    s.size = 64;
    const auto a = Clock::now();
    FramePtr first = render_text(s, 1.0);
    const double cold = ms(a, Clock::now());
    std::vector<double> again;
    for (int i = 0; i < 40; ++i) {
        const auto b = Clock::now();
        FramePtr f = render_text(s, 1.0);
        again.push_back(ms(b, Clock::now()));
        (void)f;
    }
    const Pct q = pct(again);
    line(out, "titles    first raster %.2f ms; 40 repeats median %.2f ms  p95 %.2f ms  (%dx%d)\n", cold, q.median, q.p95,
         first ? first->width : 0, first ? first->height : 0);
}

void bench_audio(FILE *out, const Project &p) {
    AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
    mix.seek(0);
    const std::int64_t blocks = std::max<std::int64_t>(1, av_rescale(p.duration(), AudioMixer::kRate, kSecond) / 1024);
    const auto t0 = Clock::now();
    for (std::int64_t i = 0; i < blocks; ++i)
        mix.next();
    const double secs = ms(t0, Clock::now()) / 1000.0;
    const double audio = p.duration() / double(kSecond);
    line(out, "audio     mix %.2f s of sound in %.3f s = %.1fx real time\n", audio, secs, audio / std::max(1e-9, secs));
}

void bench_export(FILE *out, const char *name, const Project &p, int threads, const std::string &path) {
    ExportSettings s = preset_settings("youtube-1080p");
    s.path = path;
    s.loudnorm = false;
    s.loudness_target = 0;
    s.render_threads = threads;
    s.speed = "veryfast";
    const ExportResult r = export_project(p, s);
    const double fps = r.wall_seconds > 0 ? r.frames / r.wall_seconds : 0;
    line(out, "export    %-22s %ld frames  %.3f s wall  %.1f fps  %.2fx realtime  graphs %d  %s\n", name, r.frames,
         r.wall_seconds, fps, r.realtime_factor, r.graphs_built, r.ok ? "ok" : r.error.c_str());
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: bench_perf_round3 MEDIA_DIR [--length L] [--out FILE]\n");
        return 2;
    }
    const std::string dir = argv[1];
    const double length = std::atof(opt(argc, argv, "--length", "8").c_str());
    const std::string out_path = opt(argc, argv, "--out", "");
    FILE *out = nullptr;
    if (!out_path.empty())
        out = std::fopen(out_path.c_str(), "w");

    line(out, "# Performance round 3 bench (%.1f s, 1920x1080 @ 30 fps, %u hardware threads)\n", length,
         std::thread::hardware_concurrency());

    const Project layered = sample_project(dir, length);
    const Project simple = simple_cut(dir, length);
    const Project titled = titled_cut(dir, length);
    const int frames = int(std::llround(length * 30));

    bench_decode(out, sample_files(dir).a, std::min(frames, 180));
    bench_titles(out);
    bench_audio(out, layered);

    bench_composite(out, "simple Full RGBA", simple, 1.0, AV_PIX_FMT_RGBA, frames);
    bench_composite(out, "simple Full YUV", simple, 1.0, AV_PIX_FMT_YUV420P, frames);
    bench_composite(out, "simple Half RGBA", simple, 0.5, AV_PIX_FMT_RGBA, frames);
    bench_composite(out, "titled Full RGBA", titled, 1.0, AV_PIX_FMT_RGBA, frames);
    bench_composite(out, "layered Full RGBA", layered, 1.0, AV_PIX_FMT_RGBA, frames);
    bench_composite(out, "layered Half RGBA", layered, 0.5, AV_PIX_FMT_RGBA, frames);
    bench_composite(out, "layered Full YUV", layered, 1.0, AV_PIX_FMT_YUV420P, frames);

    bench_scrub(out, "simple Full", simple, 1.0, 40);
    bench_scrub(out, "layered Full", layered, 1.0, 40);
    bench_drag(out, "simple Full", simple, 1.0);
    bench_drag(out, "layered Full", layered, 1.0);
    // Neighbourhood GOP scrub: 2-frame steps around 3 s, after a warm seek.
    {
        CompositorOptions co;
        co.scale = 1.0;
        co.fast_scaling = true;
        co.frame_cache_mb = 192;
        Compositor c(simple, co);
        Micros t = Micros(3.0 * kSecond);
        c.render(t);
        std::vector<double> times;
        for (int i = 0; i < 40; ++i) {
            t += (i % 2 ? -1 : 1) * simple.frame_time(2);
            t = std::clamp<Micros>(t, 0, simple.duration() - simple.frame_time(1));
            const auto a = Clock::now();
            c.render(t);
            times.push_back(ms(a, Clock::now()));
        }
        const Pct q = pct(times);
        line(out, "gopscrub  simple Full            40 steps  median %6.2f ms  p95 %6.2f ms  max %6.2f ms\n", q.median,
             q.p95, q.max);
    }
    {
        CompositorOptions co;
        co.scale = 1.0;
        co.fast_scaling = true;
        co.frame_cache_mb = 48;
        Compositor c(simple, co);
        c.set_keyframe_scrub(true);
        c.render(0);
        std::mt19937 rng(42);
        std::uniform_real_distribution<double> pos(0, 7.5);
        std::vector<double> times;
        for (int i = 0; i < 20; ++i) {
            const auto a = Clock::now();
            c.render(Micros(pos(rng) * kSecond));
            times.push_back(ms(a, Clock::now()));
        }
        const Pct q = pct(times);
        line(out, "keyscrub  simple Full            20 jumps  median %6.1f ms  p95 %6.1f ms  max %6.1f ms\n", q.median,
             q.p95, q.max);
    }

    const std::string tmp = "/tmp/lve-perf3-export";
    g_mkdir_with_parents(tmp.c_str(), 0755);
    bench_export(out, "simple 1 worker", simple, 1, tmp + "/simple-1.mp4");
    bench_export(out, "simple auto", simple, 0, tmp + "/simple-auto.mp4");
    bench_export(out, "layered 1 worker", layered, 1, tmp + "/layered-1.mp4");
    bench_export(out, "layered auto", layered, 0, tmp + "/layered-auto.mp4");
    // Two workers can stall on master when the later range fills the ready
    // map; keep the measurement, but do not block the rest of the harness.
    bench_export(out, "layered 2 workers", layered, 2, tmp + "/layered-2.mp4");
    {
        ExportSettings s = preset_settings("youtube-1080p");
        s.path = tmp + "/simple-draft.mp4";
        s.loudnorm = false;
        s.loudness_target = 0;
        s.render_threads = 1;
        s.speed = "ultrafast";
        const ExportResult r = export_project(simple, s);
        const double fps = r.wall_seconds > 0 ? r.frames / r.wall_seconds : 0;
        line(out, "export    %-22s %ld frames  %.3f s wall  %.1f fps  %.2fx realtime  graphs %d  %s%s\n", "simple draft",
             r.frames, r.wall_seconds, fps, r.realtime_factor, r.graphs_built, r.ok ? "ok" : r.error.c_str(),
             r.smart_copy ? "  smart-copy" : "");
    }
    {
        ExportSettings s = preset_settings("youtube-1080p");
        s.path = tmp + "/simple-copy.mp4";
        s.loudnorm = false;
        s.loudness_target = 0;
        s.render_threads = 1;
        s.speed = "veryfast";
        const ExportResult r = export_project(simple, s);
        const double fps = r.wall_seconds > 0 ? r.frames / r.wall_seconds : 0;
        line(out, "export    %-22s %ld frames  %.3f s wall  %.1f fps  %.2fx realtime  graphs %d  %s%s\n",
             "simple smart-copy", r.frames, r.wall_seconds, fps, r.realtime_factor, r.graphs_built,
             r.ok ? "ok" : r.error.c_str(), r.smart_copy ? "  smart-copy" : "");
    }

    if (out)
        std::fclose(out);
    return 0;
}
