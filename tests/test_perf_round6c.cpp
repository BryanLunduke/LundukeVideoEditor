// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 6C: segment smart rendering, in-memory export LUT,
// pyramid motion tracker, optical-flow background conform.
#include "../src/editor.hpp"
#include "../src/engine/analyzer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/grade.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/stabilize.hpp"
#include "../src/engine/tracker.hpp"
#include "../src/ui/timeline_view.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glib.h>
#include <dirent.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

using namespace lve;
using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

static void pump_ms(int ms_wait) {
    const gint64 end = g_get_monotonic_time() + gint64(ms_wait) * 1000;
    while (g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(1000);
    }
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

struct Decoded {
    int frames = 0;
    int errors = 0;
    std::vector<std::int64_t> dts;
    std::vector<double> luma;
};

static Decoded decode_all(const std::string &path) {
    Decoded d;
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) {
        d.errors = 1;
        return d;
    }
    avformat_find_stream_info(fmt, nullptr);
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        avformat_close_input(&fmt);
        d.errors = 1;
        return d;
    }
    AVStream *st = fmt->streams[vs];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(dec, st->codecpar);
    if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        d.errors = 1;
        return d;
    }
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    auto take = [&] {
        for (;;) {
            const int ret = avcodec_receive_frame(dec, fr);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                return;
            if (ret < 0) {
                ++d.errors;
                return;
            }
            ++d.frames;
            double sum = 0;
            int n = 0;
            if (fr->data[0]) {
                for (int y = 0; y < fr->height; y += 8)
                    for (int x = 0; x < fr->width; x += 8) {
                        sum += fr->data[0][y * fr->linesize[0] + x];
                        ++n;
                    }
            }
            d.luma.push_back(n ? sum / n : 0);
            av_frame_unref(fr);
        }
    };
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vs) {
            d.dts.push_back(pkt->dts == AV_NOPTS_VALUE ? pkt->pts : pkt->dts);
            if (avcodec_send_packet(dec, pkt) < 0)
                ++d.errors;
            take();
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(dec, nullptr);
    take();
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return d;
}

static bool dts_ok(const std::vector<std::int64_t> &dts) {
    for (std::size_t i = 1; i < dts.size(); ++i)
        if (dts[i] < dts[i - 1])
            return false;
    return true;
}

static Clip media_clip(const std::string &path, Micros in, Micros out, Micros start) {
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = out;
    return c;
}

static ExportSettings base_es(const std::string &path) {
    ExportSettings es;
    es.path = path;
    es.loudnorm = false;
    es.loudness_target = 0;
    es.captions = CaptionExport::None;
    es.chapters = false;
    es.speed = "ultrafast";
    es.crf = 18;
    es.audio = false;
    return es;
}

static double frame_mae(const AVFrame *a, const AVFrame *b) {
    if (!a || !b || a->width != b->width || a->height != b->height)
        return 1e9;
    double s = 0;
    int n = 0;
    const int step = 2;
    for (int y = 0; y < a->height; y += step)
        for (int x = 0; x < a->width; x += step) {
            s += std::abs(int(a->data[0][y * a->linesize[0] + x]) - int(b->data[0][y * b->linesize[0] + x]));
            ++n;
        }
    return n ? s / n : 0;
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-perf6c-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), TRUE);
    app_settings::set_bool("tour-seen", true);

    const int W = 320, H = 180, FPS = 30, FRAMES = 180;
    const std::string path = dir + "/clip.mp4";
    testmedia::make_video(path, W, H, FRAMES, FPS, [](int n, int x, int y) { return 20 + ((x + 3 * n + y) & 90); }, 0,
                          true);

    // ---- Mixed timeline: long plain clip + a title in the middle.
    {
        Project p;
        p.width = W;
        p.height = H;
        p.fps_num = FPS;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(path, 0, p.frame_time(FRAMES), 0));
        const int ov = p.add_track(TrackKind::Overlay, "T");
        Clip title;
        title.kind = ClipKind::Text;
        title.text.text = "Mid";
        title.in = 0;
        title.out = p.frame_time(12);
        title.start = p.frame_time(80);
        p.add_clip(ov, title);

        ExportSettings smart = base_es(dir + "/mixed.mp4");
        const auto t0 = Clock::now();
        const ExportResult er = export_project(p, smart);
        const double smart_ms = ms(t0, Clock::now());
        std::printf("mixed smart ok=%d smart=%d partial=%d frames=%ld codec=%s %.1f ms\n", int(er.ok), int(er.smart_copy),
                    int(er.partial_smart), er.frames, er.video_codec.c_str(), smart_ms);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        CHECK(er.partial_smart);
        const Decoded d = decode_all(smart.path);
        CHECK(d.errors == 0);
        CHECK(d.frames == FRAMES);
        CHECK(dts_ok(d.dts));
        CHECK(d.frames == FRAMES);

        setenv("LVE_NO_SMART_COPY", "1", 1);
        ExportSettings full = base_es(dir + "/mixed-full.mp4");
        const auto t1 = Clock::now();
        const ExportResult rr = export_project(p, full);
        const double full_ms = ms(t1, Clock::now());
        unsetenv("LVE_NO_SMART_COPY");
        CHECK(rr.ok && !rr.smart_copy);
        const Decoded rd = decode_all(full.path);
        CHECK(rd.errors == 0 && rd.frames == FRAMES);
        const double smart_fps = smart_ms > 0 ? FRAMES * 1000.0 / smart_ms : 0;
        const double full_fps = full_ms > 0 ? FRAMES * 1000.0 / full_ms : 0;
        std::printf("mixed export fps smart=%.1f full=%.1f\n", smart_fps, full_fps);
        CHECK(smart_fps > 0 && full_fps > 0);
        if (d.luma.size() > 10 && rd.luma.size() > 10)
            CHECK(std::fabs(d.luma[5] - rd.luma[5]) < 22.0);
    }

    // ---- Graded clip in the middle of a plain timeline.
    {
        const std::string a = dir + "/a.mp4";
        const std::string b = dir + "/b.mp4";
        testmedia::make_video(a, W, H, 45, FPS, [](int n, int x, int y) { return 30 + ((x + n + y) & 70); });
        testmedia::make_video(b, W, H, 30, FPS, [](int n, int x, int y) { return 50 + ((x + 2 * n + y) & 60); });
        Project p;
        p.width = W;
        p.height = H;
        p.fps_num = FPS;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(a, 0, p.frame_time(45), 0));
        Clip mid = media_clip(b, 0, p.frame_time(30), p.frame_time(45));
        mid.grade.contrast = 1.25;
        p.add_clip(vt, mid);
        p.add_clip(vt, media_clip(a, 0, p.frame_time(45), p.frame_time(75)));
        ExportSettings es = base_es(dir + "/graded-mid.mp4");
        const ExportResult er = export_project(p, es);
        std::printf("graded-mid smart=%d partial=%d ok=%d frames=%ld\n", int(er.smart_copy), int(er.partial_smart),
                    int(er.ok), er.frames);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        CHECK(er.partial_smart);
        const Decoded d = decode_all(es.path);
        CHECK(d.errors == 0);
        CHECK(d.frames == 120);
        CHECK(dts_ok(d.dts));
    }

    // ---- In-memory export LUT: no .cube files, tight MAE vs lut3d path.
    {
        Project p;
        p.width = W;
        p.height = H;
        p.fps_num = FPS;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip c = media_clip(path, 0, p.frame_time(90), 0);
        c.grade.contrast = 1.2;
        c.grade.saturation = 0.85;
        p.add_clip(vt, c);
        const std::string grades = cache_dir("grades");

        CompositorOptions lut3d;
        lut3d.out_format = AV_PIX_FMT_YUV420P;
        lut3d.ram_grade = false;
        Compositor ref(p, lut3d);
        CompositorOptions ram;
        ram.out_format = AV_PIX_FMT_YUV420P;
        ram.ram_grade = true;
        Compositor fast(p, ram);
        FramePtr a = ref.render(p.frame_time(4));
        FramePtr b = fast.render(p.frame_time(4));
        const double mae = frame_mae(a.get(), b.get());
        std::printf("export LUT MAE vs lut3d %.3f fast_frames=%d graphs=%d\n", mae, fast.fast_frames(),
                    fast.graphs_built());
        CHECK(mae <= 1.5);
        const auto c0 = Clock::now();
        for (int i = 0; i < 60; ++i)
            ref.render(p.frame_time(i % 90));
        const double lut_comp = ms(c0, Clock::now()) / 60.0;
        const auto c1 = Clock::now();
        for (int i = 0; i < 60; ++i)
            fast.render(p.frame_time(i % 90));
        const double ram_comp = ms(c1, Clock::now()) / 60.0;
        std::printf("grade composite ms/frame lut3d=%.2f ram=%.2f\n", lut_comp, ram_comp);

        setenv("LVE_LUT3D_EXPORT", "1", 1);
        ExportSettings slow = base_es(dir + "/graded-lut3d.mp4");
        const auto t0 = Clock::now();
        const ExportResult er0 = export_project(p, slow);
        const double lut_ms = ms(t0, Clock::now());
        unsetenv("LVE_LUT3D_EXPORT");
        CHECK(er0.ok);

        const int cubes0 = count_cubes(grades);
        ExportSettings es = base_es(dir + "/graded-export.mp4");
        const auto t1 = Clock::now();
        const ExportResult er = export_project(p, es);
        const double ram_ms = ms(t1, Clock::now());
        CHECK(er.ok);
        std::printf("grade export ms lut3d=%.1f ram=%.1f (%.2f vs %.2f ms/frame)\n", lut_ms, ram_ms, lut_ms / 90.0,
                    ram_ms / 90.0);
        const int cubes1 = count_cubes(grades);
        std::printf("cube files before export=%d after=%d\n", cubes0, cubes1);
        CHECK(cubes1 == cubes0);
        const Decoded d = decode_all(es.path);
        CHECK(d.errors == 0 && d.frames == 90);
        CHECK(fast.describe(p.frame_time(4)).find("lut3d") == std::string::npos);
    }

    // ---- Motion tracker: moving square, accuracy and speed.
    {
        const std::string track_media = dir + "/track.mp4";
        testmedia::make_video(track_media, 160, 90, 16, 10, [](int n, int x, int y) {
            const int cx = 20 + n * 5, cy = 28 + n * 2;
            return (x >= cx && x < cx + 16 && y >= cy && y < cy + 16) ? 220 : 16;
        });
        TrackRequest req;
        req.path = track_media;
        req.clip_in = 0;
        req.clip_out = 16 * kSecond / 10;
        req.box = {20, 28, 16, 16};
        req.project_w = 160;
        req.project_h = 90;
        req.source_w = 160;
        req.source_h = 90;
        req.fps = 10;
        const auto t0 = Clock::now();
        TrackResult tr = track_region(req);
        const double track_ms = ms(t0, Clock::now());
        CHECK(tr.ok && tr.samples.size() >= 12);
        double worst = 0;
        for (std::size_t i = 0; i < tr.samples.size(); ++i) {
            const double expect_x = 20 + int(i) * 5 + 8;
            const double expect_y = 28 + int(i) * 2 + 8;
            worst = std::max(worst, std::hypot(tr.samples[i].x - expect_x, tr.samples[i].y - expect_y));
        }
        std::printf("tracker worst error %.2f px, %.2f ms/frame (%zu frames)\n", worst,
                    track_ms / std::max<std::size_t>(1, tr.samples.size()), tr.samples.size());
        CHECK(worst <= 2.0);
    }

    // ---- Optical flow: background conform, render bar, export progress/cancel.
    if (filter_available("minterpolate")) {
        const std::string slow = dir + "/slow.mp4";
        testmedia::make_video(slow, 160, 90, 12, 15, [](int n, int x, int y) { return 40 + ((x + n + y) & 50); });
        Editor ed;
        TimelineView tv(ed);
        Gtk::Window win;
        win.set_default_size(800, 600);
        win.add(tv);
        win.show_all();
        pump_ms(40);
        ed.edit("flow", [&](Project &p) {
            p.fps_num = 30;
            p.width = 160;
            p.height = 90;
            const int vt = p.tracks.front().id;
            Clip c = media_clip(slow, 0, 12 * kSecond / 15, 0);
            c.source_length = 12 * kSecond / 15;
            c.interp.motion = 2;
            p.add_clip(vt, c);
            return true;
        });
        const int id = ed.project.tracks.front().clips.back().id;
        tv.refresh();
        pump_ms(40);
        const int before = int(clip_heavy_cache(*ed.project.clip(id)));
        std::printf("flow bar after enable %d\n", before);
        CHECK(before == int(HeavyCache::Missing) || before == int(HeavyCache::Running) ||
              before == int(HeavyCache::Ready));
        CHECK(flow_wait_idle(60000) || flow_ready(*ed.project.clip(id), ed.project.fps()));
        tv.refresh();
        pump_ms(40);
        const int after = tv.render_bar_state(id);
        std::printf("flow bar after wait %d ready=%d\n", after, int(flow_ready(*ed.project.clip(id), ed.project.fps())));
        CHECK(flow_ready(*ed.project.clip(id), ed.project.fps()));
        CHECK(after == int(HeavyCache::Ready) || after == 0);

        // Fresh clip: export reports progress during conform and honours cancel.
        const std::string slow2 = dir + "/slow2.mp4";
        testmedia::make_video(slow2, 160, 90, 18, 12, [](int n, int x, int) { return 22 + ((x + 2 * n) & 40); });
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 30;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip c = media_clip(slow2, 0, 18 * kSecond / 12, 0);
        c.interp.motion = 2;
        p.add_clip(vt, c);
        flow_cancel_all();
        std::vector<double> seen;
        ExportSettings es = base_es(dir + "/flow-cancel.mp4");
        es.progress = [&](double f) {
            seen.push_back(f);
            return f < 0.04;
        };
        const ExportResult er = export_project(p, es);
        std::printf("flow export cancelled=%d samples=%zu first=%.3f last=%.3f\n", int(er.cancelled), seen.size(),
                    seen.empty() ? -1 : seen.front(), seen.empty() ? -1 : seen.back());
        CHECK(!seen.empty());
        bool nonzero = false, mono = true;
        for (std::size_t i = 0; i < seen.size(); ++i) {
            if (seen[i] > 0)
                nonzero = true;
            if (i && seen[i] + 1e-9 < seen[i - 1])
                mono = false;
        }
        CHECK(nonzero);
        CHECK(mono);
        CHECK(er.cancelled);

        // Uncancelled export after background ready still writes a file.
        flow_ensure(c, p.fps());
        ExportSettings ok = base_es(dir + "/flow-ok.mp4");
        const ExportResult done = export_project(p, ok);
        CHECK(done.ok);
        win.hide();
    } else {
        std::printf("minterpolate not available; optical-flow checks skipped\n");
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    else
        std::printf("perf_round6c OK\n");
    return failures ? 1 : 0;
}
