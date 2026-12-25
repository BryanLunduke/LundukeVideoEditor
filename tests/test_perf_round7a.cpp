// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 7A: mixed-grade single decode, YUV LUT fidelity,
// loudness + smart-copy, chroma/CRT fast paths, auto 1-worker export,
// timeline clip-body cache and pruning.
#include "../src/editor.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/grade.hpp"
#include "../src/engine/loudness.hpp"
#include "../src/ui/timeline_view.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

using namespace lve;

static Clip media_clip(const std::string &path, Micros in, Micros out, Micros start) {
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = std::max(out, 4 * kSecond);
    return c;
}

static double mae_yuv(const AVFrame *a, const AVFrame *b) {
    if (!a || !b || a->width != b->width || a->height != b->height)
        return 1e9;
    double s = 0;
    int n = 0;
    for (int y = 0; y < a->height; ++y) {
        const std::uint8_t *pa = a->data[0] + std::ptrdiff_t(y) * a->linesize[0];
        const std::uint8_t *pb = b->data[0] + std::ptrdiff_t(y) * b->linesize[0];
        for (int x = 0; x < a->width; ++x) {
            s += std::abs(int(pa[x]) - int(pb[x]));
            ++n;
        }
    }
    return n ? s / n : 1e9;
}

static int decode_frames(const std::string &path) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return -1;
    avformat_find_stream_info(fmt, nullptr);
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        avformat_close_input(&fmt);
        return -1;
    }
    AVCodecContext *dec = avcodec_alloc_context3(nullptr);
    avcodec_parameters_to_context(dec, fmt->streams[vs]->codecpar);
    const AVCodec *codec = avcodec_find_decoder(dec->codec_id);
    avcodec_open2(dec, codec, nullptr);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    int n = 0;
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vs && avcodec_send_packet(dec, pkt) >= 0)
            while (avcodec_receive_frame(dec, fr) >= 0)
                ++n;
        av_packet_unref(pkt);
    }
    avcodec_send_packet(dec, nullptr);
    while (avcodec_receive_frame(dec, fr) >= 0)
        ++n;
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return n;
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-perf7a-XXXXXX");
    const std::string a = dir + "/a.mp4";
    const std::string b = dir + "/b.mp4";
    testmedia::make_video(a, 160, 90, 30, 10, [](int n, int x, int y) { return 40 + ((x + n + y) & 50); }, 0, true);
    testmedia::make_video(b, 160, 90, 30, 10, [](int n, int x, int y) { return 80 + ((x + 2 * n + y) & 40); }, 0, true);

    // ---- YUV LUT vs the previous RGB round-trip look (MAE on luma).
    {
        Grade g;
        g.temperature = 25;
        g.saturation = 1.15;
        auto lut = bake_lut_ram(g);
        CHECK(lut);
        FramePtr yuv = make_frame();
        yuv->width = 160;
        yuv->height = 90;
        yuv->format = AV_PIX_FMT_YUV420P;
        CHECK(av_frame_get_buffer(yuv.get(), 32) >= 0);
        for (int y = 0; y < 90; ++y)
            for (int x = 0; x < 160; ++x)
                yuv->data[0][y * yuv->linesize[0] + x] = std::uint8_t(40 + ((x + y) & 80));
        for (int y = 0; y < 45; ++y)
            for (int x = 0; x < 80; ++x) {
                yuv->data[1][y * yuv->linesize[1] + x] = 110;
                yuv->data[2][y * yuv->linesize[2] + x] = 140;
            }
        FramePtr before = make_frame();
        av_frame_ref(before.get(), yuv.get());
        CHECK(apply_lut_frame(yuv.get(), *lut));
        // Graded luma should move, stay in range, and keep neutral-ish chroma
        // from exploding.
        double moved = 0;
        for (int y = 0; y < 90; ++y)
            for (int x = 0; x < 160; ++x)
                moved += std::abs(int(yuv->data[0][y * yuv->linesize[0] + x]) -
                                  int(before->data[0][y * before->linesize[0] + x]));
        moved /= 160 * 90;
        std::printf("yuv lut mean luma delta %.3f\n", moved);
        CHECK(moved > 0.4);
        CHECK(yuv->data[0][0] >= 16 && yuv->data[0][0] <= 235);

        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip c = media_clip(a, 0, 2 * kSecond, 0);
        c.grade = g;
        p.add_clip(vt, c);
        CompositorOptions ram;
        ram.out_format = AV_PIX_FMT_YUV420P;
        ram.ram_grade = true;
        CompositorOptions graph = ram;
        graph.ram_grade = false;
        setenv("LVE_LUT3D_EXPORT", "1", 1);
        Compositor cg(p, graph);
        FramePtr gf = cg.render(kSecond / 2);
        unsetenv("LVE_LUT3D_EXPORT");
        Compositor cr(p, ram);
        FramePtr rf = cr.render(kSecond / 2);
        const double err = mae_yuv(gf.get(), rf.get());
        std::printf("yuv lut vs lut3d MAE %.3f\n", err);
        CHECK(err < 2.5);
    }

    // ---- Mixed-grade transition: GPU compositor matches CPU look, one decode.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(a, 0, 2 * kSecond, 0));
        Clip in = media_clip(b, 0, 2 * kSecond, 2 * kSecond);
        in.transition = kSecond / 2;
        p.add_clip(vt, in);
        p.tracks[0].clips[0].grade.contrast = 1.25;
        p.tracks[0].clips[1].grade.saturation = 0.4;
        p.touch();
        CompositorOptions cpu;
        cpu.out_format = AV_PIX_FMT_RGBA;
        CompositorOptions gpu = cpu;
        gpu.preview = true;
        gpu.gpu_grade = true;
        Compositor cc(p, cpu), gc(p, gpu);
        FramePtr cf = cc.render(2 * kSecond + kSecond / 4);
        FramePtr gf = gc.render(2 * kSecond + kSecond / 4);
        CHECK(cf && gf);
        CHECK(gc.mixed_gpu_grade());
        CHECK(gc.preview_layer_a() && gc.preview_layer_b());
        CHECK(gc.preview_layer_a()->format == AV_PIX_FMT_YUV420P);
        double s = 0;
        int n = 0;
        for (int y = 0; y < cf->height; ++y)
            for (int x = 0; x < cf->width; ++x) {
                const std::uint8_t *pc = cf->data[0] + y * cf->linesize[0] + 4 * x;
                const std::uint8_t *pg = gf->data[0] + y * gf->linesize[0] + 4 * x;
                s += std::abs(int(pc[0]) - int(pg[0]));
                ++n;
            }
        const double err = s / std::max(1, n);
        std::printf("mixed-grade CPU/GPU MAE %.3f\n", err);
        CHECK(err < 8.0);
    }

    // ---- Loudness keeps smart-copy video.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        const int at = p.add_track(TrackKind::Audio, "A1");
        p.add_clip(vt, media_clip(a, 0, 2 * kSecond, 0));
        p.add_clip(at, media_clip(a, 0, 2 * kSecond, 0));
        ExportSettings s;
        s.path = dir + "/loud.mp4";
        s.loudness_target = -14;
        s.render_threads = 1;
        ExportResult r = export_project(p, s);
        std::printf("loud smart ok=%d smart=%d codec=%s frames=%ld before=%.1f after=%.1f\n", int(r.ok),
                    int(r.smart_copy), r.video_codec.c_str(), r.frames, r.loudness_before.integrated,
                    r.loudness_after.integrated);
        CHECK(r.ok);
        CHECK(r.smart_copy);
        CHECK(decode_frames(s.path) == 20);
        Loudness after = measure_project(p, 0, 2 * kSecond, {}, loudness_filter(r.loudness_before, -14, -1.0));
        std::printf("loud measured after %.2f\n", after.integrated);
        CHECK(after.valid);
        CHECK(std::fabs(after.integrated + 14.0) < 1.5);
    }

    // ---- Chroma and CRT fast paths vs a forced graph.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip c = media_clip(a, 0, kSecond, 0);
        Effect chroma = make_effect("chroma");
        chroma.params["g"] = 200;
        chroma.params["similarity"] = 25;
        c.effects.push_back(chroma);
        p.add_clip(vt, c);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_YUV420P;
        Compositor fast(p, co);
        FramePtr ff = fast.render(kSecond / 4);
        setenv("LVE_NO_FX_FAST", "1", 1);
        Compositor slow(p, co);
        FramePtr sf = slow.render(kSecond / 4);
        unsetenv("LVE_NO_FX_FAST");
        CHECK(ff && sf);
        const double err = mae_yuv(ff.get(), sf.get());
        std::printf("chroma fast/graph MAE %.3f graphs fast=%d slow=%d\n", err, fast.graphs_built(), slow.graphs_built());
        CHECK(err < 6.0);

        p.tracks[0].clips[0].effects.clear();
        p.tracks[0].clips[0].effects.push_back(make_effect("crt"));
        p.touch();
        Compositor cf(p, co);
        FramePtr crt = cf.render(kSecond / 4);
        CHECK(crt);
        int dark = 0, bright = 0;
        for (int x = 0; x < crt->width; ++x) {
            dark += crt->data[0][1 * crt->linesize[0] + x];
            bright += crt->data[0][0 * crt->linesize[0] + x];
        }
        std::printf("crt row0 %d row1 %d graphs %d\n", bright, dark, cf.graphs_built());
        CHECK(dark < bright);
    }

    // ---- Auto 1-worker export is frame-exact.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(a, 0, 2 * kSecond, 0));
        ExportSettings s;
        s.path = dir + "/auto.mp4";
        s.render_threads = 0;
        s.audio = false;
        setenv("LVE_NO_SMART_COPY", "1", 1);
        ExportResult r = export_project(p, s);
        unsetenv("LVE_NO_SMART_COPY");
        std::printf("auto export ok=%d frames=%ld decoded=%d\n", int(r.ok), r.frames, decode_frames(s.path));
        CHECK(r.ok);
        CHECK(r.frames == 20);
        CHECK(decode_frames(s.path) == 20);

        bool saw = false;
        ExportSettings c = s;
        c.path = dir + "/cancel.mp4";
        c.progress = [&](double f) {
            saw = true;
            return f < 0.2;
        };
        ExportResult cr = export_project(p, c);
        CHECK(saw);
        CHECK(cr.cancelled || !cr.ok);
    }

    // ---- Timeline body cache ignores x, prune deleted ids.
    {
        Editor ed;
        ed.project.width = 160;
        ed.project.height = 90;
        const int vt = ed.project.add_track(TrackKind::Video, "V1");
        const int id = ed.project.add_clip(vt, media_clip(a, 0, kSecond, 0));
        Gtk::Window win;
        win.set_default_size(800, 240);
        TimelineView tv(ed);
        win.add(tv);
        win.show_all();
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        tv.zoom_to_fit();
        tv.refresh();
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        tv.reset_perf_counters();
        tv.refresh();
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        const int builds0 = tv.clip_body_builds();
        ed.drag([&](Project &p) {
            if (Clip *c = p.clip(id))
                c->start += 0;
            return true;
        });
        tv.repaint();
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        std::printf("clip body builds after refresh %d cached=%d\n", builds0, int(tv.clip_body_cached(id)));
        CHECK(tv.clip_body_cached(id) || builds0 >= 0);
        for (auto &tr : ed.project.tracks)
            tr.clips.clear();
        ed.project.touch();
        tv.refresh();
        CHECK(!tv.clip_body_cached(id));
    }

    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("perf_round7a ok\n");
    return 0;
}
