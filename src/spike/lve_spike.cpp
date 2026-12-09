// SPDX-License-Identifier: GPL-3.0-or-later
//
// lve-spike: the engine spike without a GUI.
//
//   lve-spike samples DIR [--seconds S]   generated media + proxies
//   lve-spike export DIR OUT.mp4 [--length L] [--crf N]   (CRF 0 = lossless)
//   lve-spike frame DIR SECONDS OUT.png [--half] [--proxy]
//   lve-spike compare DIR OUT.mp4 [--length L]   preview vs export, PSNR
//   lve-spike bench DIR [--length L]      the numbers for the go/no-go call
//   lve-spike graph DIR SECONDS           print the filter graph at a time

#include "../engine/audio_mixer.hpp"
#include "../engine/compositor.hpp"
#include "../engine/exporter.hpp"
#include "../engine/media.hpp"
#include "../engine/project_io.hpp"
#include "../engine/samples.hpp"

#include <cairo.h>

#include <algorithm>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <sys/stat.h>
#include <vector>

using namespace lve;
using Clock = std::chrono::steady_clock;

namespace {

double ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

long status_kb(const char *key) {
    std::ifstream in("/proc/self/status");
    std::string line;
    const std::size_t n = std::strlen(key);
    while (std::getline(in, line))
        if (line.compare(0, n, key) == 0)
            return std::atol(line.c_str() + n + 1);
    return 0;
}

struct Pct {
    double median, p95, max, mean;
};
Pct pct(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    Pct p{};
    if (v.empty())
        return p;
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
bool flag(int argc, char **argv, const char *name) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], name) == 0)
            return true;
    return false;
}

void save_png(const AVFrame *rgba, const std::string &path) {
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, rgba->width, rgba->height);
    unsigned char *dst = cairo_image_surface_get_data(s);
    const int stride = cairo_image_surface_get_stride(s);
    for (int y = 0; y < rgba->height; ++y) {
        const unsigned char *in = rgba->data[0] + std::ptrdiff_t(y) * rgba->linesize[0];
        unsigned char *out = dst + std::ptrdiff_t(y) * stride;
        for (int x = 0; x < rgba->width; ++x) {
            out[4 * x + 0] = in[4 * x + 2];
            out[4 * x + 1] = in[4 * x + 1];
            out[4 * x + 2] = in[4 * x + 0];
            out[4 * x + 3] = 255;
        }
    }
    cairo_surface_mark_dirty(s);
    cairo_surface_write_to_png(s, path.c_str());
    cairo_surface_destroy(s);
}

FramePtr to_rgba(const AVFrame *f) {
    FramePtr out = make_frame();
    out->width = f->width;
    out->height = f->height;
    out->format = AV_PIX_FMT_RGBA;
    check(av_frame_get_buffer(out.get(), 0), "rgba");
    SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), f->width, f->height,
                                     AV_PIX_FMT_RGBA, SWS_BICUBIC, nullptr, nullptr, nullptr);
    // HD video is BT.709, the same matrix the preview uses.
    sws_setColorspaceDetails(sws, sws_getCoefficients(SWS_CS_ITU709), 0, sws_getCoefficients(SWS_CS_ITU709), 1, 0,
                             1 << 16, 1 << 16);
    sws_scale(sws, f->data, f->linesize, 0, f->height, out->data, out->linesize);
    sws_freeContext(sws);
    return out;
}

double psnr(const AVFrame *a, const AVFrame *b) {
    double se = 0;
    long n = 0;
    for (int y = 0; y < a->height; ++y) {
        const unsigned char *pa = a->data[0] + std::ptrdiff_t(y) * a->linesize[0];
        const unsigned char *pb = b->data[0] + std::ptrdiff_t(y) * b->linesize[0];
        for (int x = 0; x < a->width * 4; ++x) {
            if (x % 4 == 3)
                continue;
            const double d = double(pa[x]) - pb[x];
            se += d * d;
            ++n;
        }
    }
    const double mse = se / std::max(1L, n);
    return mse <= 1e-9 ? 99.0 : 10 * std::log10(255.0 * 255.0 / mse);
}

bool exists(const std::string &p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0;
}

// The spike keeps proxies next to the samples (sample.mp4 -> sample.proxy.mp4).
std::string spike_proxy_path(const std::string &path) {
    const auto dot = path.rfind('.');
    return (dot == std::string::npos ? path : path.substr(0, dot)) + ".proxy.mp4";
}

std::string spike_proxy(const std::string &path) {
    const std::string p = spike_proxy_path(path);
    return exists(p) ? p : std::string();
}

int cmd_samples(const std::string &dir, double seconds) {
    ::mkdir(dir.c_str(), 0755);
    const auto t0 = Clock::now();
    const SampleFiles f = make_samples(dir, seconds, true);
    const auto t1 = Clock::now();
    std::printf("samples: %.1f s of media in %.1f s\n", seconds, ms(t0, t1) / 1000);
    for (const auto &src : {f.a, f.b}) {
        const std::string proxy = spike_proxy_path(src);
        const double secs = make_proxy(src, proxy);
        std::printf("proxy: %s in %.2f s (%.1fx real time)\n", proxy.c_str(), secs, seconds / secs);
    }
    return 0;
}

double samples_length(const std::string &dir) {
    VideoSource v(sample_files(dir).a);
    // Samples are made 2/3 of the project length.
    return std::floor(v.duration() / double(kSecond) * 1.5 + 0.01);
}

int cmd_export(const std::string &dir, const std::string &out, double length, int crf) {
    Project p = sample_project(dir, length);
    ExportOptions o;
    o.path = out;
    o.crf = crf;
    if (std::getenv("LVE_TRACE_RSS")) {
        long frame = 0;
        o.progress = [&frame](double) {
            if (++frame % 60 == 0)
                std::printf("  frame %ld: RSS %.0f MB\n", frame, status_kb("VmRSS:") / 1024.0);
            return true;
        };
    }
    const ExportResult r = export_project(p, o);
    struct stat st{};
    ::stat(out.c_str(), &st);
    std::printf("export: %ld frames, %.2f s of video in %.2f s = %.2fx real time, %.1f MB, %d graphs, peak RSS %.0f MB\n",
                r.frames, r.seconds_of_video, r.wall_seconds, r.realtime_factor, st.st_size / 1e6, r.graphs_built,
                status_kb("VmHWM:") / 1024.0);
    return 0;
}

int cmd_frame(const std::string &dir, double t, const std::string &out, bool half, bool proxy) {
    Project p = sample_project(dir, samples_length(dir));
    CompositorOptions co;
    co.scale = half ? 0.5 : 1.0;
    if (proxy)
            co.proxy_for = spike_proxy;
    Compositor c(p, co);
    FramePtr f = c.render(Micros(t * kSecond));
    save_png(f.get(), out);
    std::printf("frame: %dx%d at %.3f s -> %s\n", f->width, f->height, t, out.c_str());
    return 0;
}

// Export frames match preview frames: same graph, so the only difference
// should be H.264 compression.
int cmd_compare(const std::string &dir, const std::string &mp4, double length, double min_psnr) {
    Project p = sample_project(dir, length);
    CompositorOptions co;
    Compositor c(p, co);
    VideoSource exported(mp4);
    int bad = 0;
    // Mid-frame times avoid rounding on frame edges.
    const double fps = p.fps();
    for (double frac : {0.05, 0.2, 0.4, 0.55, 0.8, 0.95}) {
        const std::int64_t k = std::int64_t(frac * length * fps);
        const Micros t = p.frame_time(k);
        FramePtr prev = c.render(t);
        const AVFrame *e = exported.frame_at(t + kSecond / (4 * p.fps_num / p.fps_den));
        FramePtr er = to_rgba(e);
        const double db = psnr(prev.get(), er.get());
        std::printf("compare: frame %lld (%.2f s) PSNR %.1f dB\n", static_cast<long long>(k), t / 1e6, db);
        if (db < min_psnr) {
            ++bad;
            if (const char *dump = std::getenv("LVE_COMPARE_DUMP")) {
                save_png(prev.get(), std::string(dump) + "/preview-" + std::to_string(k) + ".png");
                save_png(er.get(), std::string(dump) + "/export-" + std::to_string(k) + ".png");
            }
        }
    }
    return bad ? 1 : 0;
}

int cmd_bench(const std::string &dir, double length) {
    std::printf("# lve-spike bench (%.0f s sample project, 1920x1080 @ 30 fps)\n", length);
    const long rss0 = status_kb("VmRSS:");

    // 1. Preview render speed, playing straight through.
    struct Mode {
        const char *name;
        double scale;
        bool proxy;
    };
    const Mode modes[] = {{"Full", 1.0, false}, {"Half", 0.5, false}, {"Half + proxies", 0.5, true}};
    for (const Mode &m : modes) {
        Project p = sample_project(dir, length);
        CompositorOptions co;
        co.scale = m.scale;
        if (m.proxy)
            co.proxy_for = spike_proxy;
        Compositor c(p, co);
        const std::int64_t n = std::int64_t(length * p.fps());
        std::vector<double> times;
        const auto t0 = Clock::now();
        for (std::int64_t k = 0; k < n; ++k) {
            const auto a = Clock::now();
            FramePtr f = c.render(p.frame_time(k));
            times.push_back(ms(a, Clock::now()));
        }
        const double secs = ms(t0, Clock::now()) / 1000;
        const Pct q = pct(times);
        std::printf("preview %-15s %4lld frames in %5.2f s = %6.1f fps  (frame median %.1f ms, p95 %.1f ms, max %.1f ms; "
                    "%d graphs)\n",
                    m.name, static_cast<long long>(n), secs, n / secs, q.median, q.p95, q.max, c.graphs_built());
    }

    // 2. Scrub: jump to random times, time to the composited frame.
    for (const Mode &m : modes) {
        Project p = sample_project(dir, length);
        CompositorOptions co;
        co.scale = m.scale;
        if (m.proxy)
            co.proxy_for = spike_proxy;
        Compositor c(p, co);
        c.render(0);
        std::mt19937 rng(42);
        std::uniform_real_distribution<double> pos(0, length - 0.1);
        std::vector<double> times;
        for (int i = 0; i < 60; ++i) {
            const Micros t = Micros(pos(rng) * kSecond);
            const auto a = Clock::now();
            FramePtr f = c.render(t);
            times.push_back(ms(a, Clock::now()));
        }
        const Pct q = pct(times);
        std::printf("scrub   %-15s 60 random jumps: median %.0f ms, p95 %.0f ms, max %.0f ms\n", m.name, q.median, q.p95,
                    q.max);
    }
    // Scrub by dragging: small steps forward and back.
    for (const Mode &m : modes) {
        Project p = sample_project(dir, length);
        CompositorOptions co;
        co.scale = m.scale;
        if (m.proxy)
            co.proxy_for = spike_proxy;
        Compositor c(p, co);
        std::vector<double> times;
        Micros t = Micros(3.0 * kSecond);
        c.render(t);
        for (int i = 0; i < 60; ++i) {
            t += (i / 15) % 2 ? -Micros(0.2 * kSecond) : Micros(0.25 * kSecond);
            const auto a = Clock::now();
            FramePtr f = c.render(t);
            times.push_back(ms(a, Clock::now()));
        }
        const Pct q = pct(times);
        std::printf("drag    %-15s 60 steps of 0.2-0.25 s, both ways: median %.0f ms, p95 %.0f ms, max %.0f ms\n",
                    m.name, q.median, q.p95, q.max);
    }

    // 3. Live change: PiP opacity slider (an edit, so the graph rebuilds).
    {
        Project p = sample_project(dir, length);
        CompositorOptions co;
        co.scale = 0.5;
        Compositor c(p, co);
        const Micros t = Micros(length / 3 * kSecond);
        c.render(t);
        std::vector<double> times;
        Clip *pip = nullptr;
        for (auto &tr : p.tracks)
            for (auto &cl : tr.clips)
                if (!cl.fit && cl.kind == ClipKind::Media)
                    pip = &cl;
        for (int i = 0; i < 30; ++i) {
            pip->xf.opacity = 0.3 + 0.02 * i;
            p.touch();
            const auto a = Clock::now();
            FramePtr f = c.render(t);
            times.push_back(ms(a, Clock::now()));
        }
        const Pct q = pct(times);
        std::printf("live    PiP opacity edit, Half, rebuild + frame: median %.1f ms, p95 %.1f ms\n", q.median, q.p95);
    }

    // 4. Audio mix through the graph.
    {
        Project p = sample_project(dir, length);
        AudioMixer mx(p, AV_SAMPLE_FMT_FLT, 1024);
        mx.seek(0);
        const auto t0 = Clock::now();
        std::int64_t samples = 0;
        bool vol_ok = false;
        while (samples < std::int64_t(length * AudioMixer::kRate)) {
            FramePtr f = mx.next();
            samples += f->nb_samples;
            if (!vol_ok && samples > AudioMixer::kRate)
                vol_ok = mx.set_track_volume(p.tracks.back().id, 0.2);
        }
        const double secs = ms(t0, Clock::now()) / 1000;
        std::printf("audio   2-track mix: %.1f s of audio in %.3f s = %.0fx real time; live volume command %s\n",
                    samples / double(AudioMixer::kRate), secs, samples / double(AudioMixer::kRate) / secs,
                    vol_ok ? "ok" : "FAILED");
    }

    // 5. Export.
    const std::string out = dir + "/bench-export.mp4";
    {
        Project p = sample_project(dir, length);
        ExportOptions o;
        o.path = out;
        const ExportResult r = export_project(p, o);
        struct stat st{};
        ::stat(out.c_str(), &st);
        std::printf("export  H.264 veryfast CRF 20 + AAC 192k: %.1f s of video in %.2f s = %.2fx real time (%.1f MB)\n",
                    r.seconds_of_video, r.wall_seconds, r.realtime_factor, st.st_size / 1e6);
    }
    std::printf("memory  RSS at start %.0f MB, peak %.0f MB (one process: everything above)\n", rss0 / 1024.0,
                status_kb("VmHWM:") / 1024.0);
    return cmd_compare(dir, out, length, 30.0);
}

}  // namespace

int main(int argc, char **argv) {
    std::setlocale(LC_NUMERIC, "C");
    av_log_set_level(AV_LOG_ERROR);
    if (argc < 3) {
        std::fprintf(stderr,
                     "usage: lve-spike samples DIR [--seconds S]\n"
                     "       lve-spike export DIR OUT.mp4 [--length L] [--crf N]\n"
                     "       lve-spike frame DIR SECONDS OUT.png [--half] [--proxy]\n"
                     "       lve-spike compare DIR OUT.mp4 [--length L] [--min-psnr DB]\n"
                     "       lve-spike bench DIR [--length L]\n"
                     "       lve-spike graph DIR SECONDS\n"
                     "       lve-spike demo DIR            (demo media and \"Desk Tour Pt 1.lve\")\n"
                     "       lve-spike render PROJECT.lve SECONDS OUT.png [--scale S] [--graph]\n"
                     "       lve-spike save DIR OUT.lve [--length L]   (the sample project as a .lve)\n");
        return 2;
    }
    const std::string cmd = argv[1];
    const std::string dir = argv[2];
    try {
        if (cmd == "samples")
            return cmd_samples(dir, std::atof(opt(argc, argv, "--seconds", "20").c_str()));
        if (cmd == "demo") {
            ::mkdir(dir.c_str(), 0755);
            std::printf("%s\n", make_demo(dir, true).c_str());
            return 0;
        }
        if (cmd == "render" && argc >= 5) {
            // lve-spike render PROJECT.lve SECONDS OUT.png [--scale S]
            Project p;
            std::string err;
            if (!load_project(dir, p, &err)) {
                std::fprintf(stderr, "lve-spike: %s\n", err.c_str());
                return 1;
            }
            CompositorOptions co;
            co.scale = std::atof(opt(argc, argv, "--scale", "1").c_str());
            Compositor c(p, co);
            const Micros t = Micros(std::atof(argv[3]) * kSecond);
            FramePtr f = c.render(t);
            save_png(f.get(), argv[4]);
            if (flag(argc, argv, "--graph"))
                std::printf("%s\n", c.describe(t).c_str());
            return 0;
        }
        const double length =
            exists(sample_files(dir).a) ? std::atof(opt(argc, argv, "--length", "0").c_str()) : 0.0;
        const double L = length > 0 ? length : samples_length(dir);
        if (cmd == "export" && argc >= 4)
            return cmd_export(dir, argv[3], L, std::atoi(opt(argc, argv, "--crf", "20").c_str()));
        if (cmd == "frame" && argc >= 5)
            return cmd_frame(dir, std::atof(argv[3]), argv[4], flag(argc, argv, "--half"), flag(argc, argv, "--proxy"));
        if (cmd == "compare" && argc >= 4)
            return cmd_compare(dir, argv[3], L, std::atof(opt(argc, argv, "--min-psnr", "30").c_str()));
        if (cmd == "bench")
            return cmd_bench(dir, L);
        if (cmd == "save" && argc >= 4) {
            Project p = sample_project(dir, L);
            for (const auto &path : {sample_files(dir).a, sample_files(dir).b, sample_files(dir).music,
                                     sample_files(dir).logo}) {
                MediaItem m;
                std::string err;
                if (probe_media(path, m, &err))
                    p.add_media(m);
            }
            std::string err;
            if (!save_project(p, argv[3], &err)) {
                std::fprintf(stderr, "lve-spike: %s\n", err.c_str());
                return 1;
            }
            return 0;
        }
        if (cmd == "graph" && argc >= 4) {
            Project p = sample_project(dir, L);
            Compositor c(p, CompositorOptions{});
            std::printf("%s\n", c.describe(Micros(std::atof(argv[3]) * kSecond)).c_str());
            return 0;
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "lve-spike: %s\n", e.what());
        return 1;
    }
    std::fprintf(stderr, "lve-spike: bad arguments\n");
    return 2;
}
