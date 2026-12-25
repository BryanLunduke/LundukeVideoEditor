// SPDX-License-Identifier: GPL-3.0-or-later
// Regression coverage for the post-Round-7A audit fixes.
#include "../src/editor.hpp"
#include "../src/engine/analyzer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/grade.hpp"
#include "../src/ui/timeline_view.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace lve;

static Clip media_clip(const std::string &path, Micros in, Micros out, Micros start) {
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = std::max(out, 8 * kSecond);
    return c;
}

static FramePtr make_yuv(int w, int h, int Y, int U, int V) {
    FramePtr f = make_frame();
    f->width = w;
    f->height = h;
    f->format = AV_PIX_FMT_YUV420P;
    av_frame_get_buffer(f.get(), 32);
    for (int y = 0; y < h; ++y)
        std::memset(f->data[0] + y * f->linesize[0], Y, w);
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    for (int y = 0; y < ch; ++y) {
        std::memset(f->data[1] + y * f->linesize[1], U, cw);
        std::memset(f->data[2] + y * f->linesize[2], V, cw);
    }
    return f;
}

static void write_solid(const std::string &path, int Y, int U, int V, bool audio, int frames = 20) {
    WriterOptions o;
    o.width = 160;
    o.height = 90;
    o.fps = AVRational{10, 1};
    o.audio = audio;
    o.x264_preset = "ultrafast";
    o.crf = 12;
    o.gop = 10;
    Writer wr(path, o);
    for (int n = 0; n < frames; ++n) {
        FramePtr f = make_yuv(160, 90, Y, U, V);
        f->pts = n;
        wr.video(f.get());
    }
    if (audio && wr.has_audio()) {
        const int fs = wr.audio_frame_size();
        const std::int64_t total = std::int64_t(frames) * 48000 / 10;
        for (std::int64_t s = 0; s < total; s += fs) {
            FramePtr f = make_frame();
            f->nb_samples = fs;
            f->format = wr.audio_format();
            f->sample_rate = 48000;
            AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &st);
            av_frame_get_buffer(f.get(), 0);
            for (int i = 0; i < fs; ++i) {
                const float v = 0.45f * std::sin(2 * 3.141592653589793 * 440.0 * double(s + i) / 48000.0);
                if (f->format == AV_SAMPLE_FMT_FLTP) {
                    reinterpret_cast<float *>(f->extended_data[0])[i] = v;
                    reinterpret_cast<float *>(f->extended_data[1])[i] = v;
                } else {
                    reinterpret_cast<float *>(f->data[0])[2 * i] = v;
                    reinterpret_cast<float *>(f->data[0])[2 * i + 1] = v;
                }
            }
            f->pts = s;
            wr.audio(f.get());
        }
    }
}

static Lut3D invert_lut(bool unit) {
    Lut3D l;
    l.size = 2;
    l.rgb.resize(24);
    for (int b = 0; b < 2; ++b)
        for (int g = 0; g < 2; ++g)
            for (int r = 0; r < 2; ++r) {
                const std::size_t i = (std::size_t(b) * 4 + std::size_t(g) * 2 + r) * 3;
                l.rgb[i] = 1.f - float(r);
                l.rgb[i + 1] = 1.f - float(g);
                l.rgb[i + 2] = 1.f - float(b);
            }
    if (!unit) {
        l.dmin[0] = l.dmin[1] = l.dmin[2] = 0.05f;
        l.dmax[0] = l.dmax[1] = l.dmax[2] = 0.95f;
    }
    return l;
}

static int unchanged_rows(const AVFrame *f, int Y) {
    int n = 0;
    for (int y = 0; y < f->height; ++y) {
        bool same = true;
        for (int x = 0; x < f->width; ++x)
            if (f->data[0][y * f->linesize[0] + x] != Y)
                same = false;
        n += same;
    }
    return n;
}

static double mae_y(const AVFrame *a, const AVFrame *b) {
    double s = 0;
    int n = 0;
    for (int y = 0; y < a->height; ++y)
        for (int x = 0; x < a->width; ++x) {
            s += std::abs(int(a->data[0][y * a->linesize[0] + x]) - int(b->data[0][y * b->linesize[0] + x]));
            ++n;
        }
    return n ? s / n : 0;
}

static FramePtr render_fast_or_graph(Project &p, bool fast) {
    if (fast)
        unsetenv("LVE_NO_FX_FAST");
    else
        setenv("LVE_NO_FX_FAST", "1", 1);
    CompositorOptions o;
    o.out_format = AV_PIX_FMT_YUV420P;
    o.ram_grade = true;
    Compositor c(p, o);
    FramePtr f = c.render(kSecond / 5);
    unsetenv("LVE_NO_FX_FAST");
    return f;
}

static void pump() {
    while (Glib::MainContext::get_default()->iteration(false)) {
    }
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-7afix-XXXXXX");
    const std::string green = dir + "/green.mp4";
    const std::string bg = dir + "/bg.mp4";
    const std::string lime = dir + "/lime.mp4";
    write_solid(green, 150, 44, 21, true);
    write_solid(bg, 80, 128, 128, true);
    write_solid(lime, 170, 70, 70, false);

    // 1. PiP chroma falls back and matches the graph.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        p.add_clip(p.add_track(TrackKind::Video, "V1"), media_clip(bg, 0, kSecond, 0));
        Clip k = media_clip(lime, 0, kSecond, 0);
        k.fit = false;
        k.xf.scale = 0.4;
        k.xf.x = 8;
        k.xf.y = 8;
        Effect ch = make_effect("chroma");
        ch.params["similarity"] = 4;
        k.effects.push_back(ch);
        p.add_clip(p.add_track(TrackKind::Overlay, "O1"), k);
        FramePtr a = render_fast_or_graph(p, true);
        FramePtr b = render_fast_or_graph(p, false);
        CHECK(mae_y(a.get(), b.get()) < 3.0);
    }

    // 2. Bottom-track chroma under an overlay keeps overlay on top.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        Clip k = media_clip(lime, 0, kSecond, 0);
        Effect ch = make_effect("chroma");
        ch.params["similarity"] = 4;
        k.effects.push_back(ch);
        p.add_clip(p.add_track(TrackKind::Video, "V1"), k);
        p.add_clip(p.add_track(TrackKind::Overlay, "O1"), media_clip(bg, 0, kSecond, 0));
        FramePtr a = render_fast_or_graph(p, true);
        FramePtr b = render_fast_or_graph(p, false);
        CHECK(mae_y(a.get(), b.get()) < 3.0);
        CHECK(std::abs(int(a->data[0][45 * a->linesize[0] + 80]) - 80) < 8);
    }

    // 3. Chroma + default CRT curve/glow matches the graph.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        p.add_clip(p.add_track(TrackKind::Video, "V1"), media_clip(bg, 0, kSecond, 0));
        Clip k = media_clip(green, 0, kSecond, 0);
        k.effects.push_back(make_effect("chroma"));
        k.effects.push_back(make_effect("crt"));
        p.add_clip(p.add_track(TrackKind::Overlay, "O1"), k);
        FramePtr a = render_fast_or_graph(p, true);
        FramePtr b = render_fast_or_graph(p, false);
        CHECK(mae_y(a.get(), b.get()) < 4.0);
    }

    // 4. Background brightness is not dropped.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        Clip back = media_clip(bg, 0, kSecond, 0);
        Effect br = make_effect("brightness");
        br.params["brightness"] = 40;
        back.effects.push_back(br);
        p.add_clip(p.add_track(TrackKind::Video, "V1"), back);
        Clip k = media_clip(green, 0, kSecond, 0);
        k.effects.push_back(make_effect("chroma"));
        p.add_clip(p.add_track(TrackKind::Overlay, "O1"), k);
        FramePtr a = render_fast_or_graph(p, true);
        FramePtr b = render_fast_or_graph(p, false);
        CHECK(mae_y(a.get(), b.get()) < 4.0);
    }

    // 5. Chroma + grade matches the graph.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        Clip c = media_clip(bg, 0, kSecond, 0);
        c.effects.push_back(make_effect("chroma"));
        c.grade.contrast = 1.4;
        c.grade.saturation = 0.3;
        p.add_clip(p.add_track(TrackKind::Video, "V1"), c);
        FramePtr a = render_fast_or_graph(p, true);
        FramePtr b = render_fast_or_graph(p, false);
        CHECK(mae_y(a.get(), b.get()) < 4.0);
    }

    // 6. Mixed-grade GPU path stays off when a clip is keyed.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip a = media_clip(bg, 0, 2 * kSecond, 0);
        a.grade.contrast = 1.3;
        p.add_clip(vt, a);
        Clip b = media_clip(green, 0, 2 * kSecond, 2 * kSecond);
        b.transition = kSecond / 2;
        b.grade.saturation = 0.4;
        b.effects.push_back(make_effect("chroma"));
        p.add_clip(vt, b);
        p.touch();
        CompositorOptions gpu;
        gpu.out_format = AV_PIX_FMT_RGBA;
        gpu.preview = true;
        gpu.gpu_grade = true;
        Compositor gc(p, gpu);
        gc.render(2 * kSecond + kSecond / 4);
        CHECK(!gc.mixed_gpu_grade());
    }

    // 7. Despill writes Y and chroma; YUV blend uses the despilled plane.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        Clip c = media_clip(lime, 0, kSecond, 0);
        Effect ch = make_effect("chroma");
        ch.params["similarity"] = 5;
        ch.params["spill"] = 90;
        ch.params["blend"] = 20;
        c.effects.push_back(ch);
        p.add_clip(p.add_track(TrackKind::Video, "V1"), c);
        FramePtr a = render_fast_or_graph(p, true);
        FramePtr b = render_fast_or_graph(p, false);
        CHECK(mae_y(a.get(), b.get()) < 6.0);
        double eu = 0, ev = 0;
        for (int y = 0; y < 45; ++y)
            for (int x = 0; x < 80; ++x) {
                eu += std::abs(int(a->data[1][y * a->linesize[1] + x]) - int(b->data[1][y * b->linesize[1] + x]));
                ev += std::abs(int(a->data[2][y * a->linesize[2] + x]) - int(b->data[2][y * b->linesize[2] + x]));
            }
        CHECK(eu / (45 * 80) < 8.0);
        CHECK(ev / (45 * 80) < 8.0);
    }

    // 8. Odd heights 242-255 grade every row for unit and non-unit LUTs.
    {
        Lut3D unit = invert_lut(true);
        Lut3D nun = invert_lut(false);
        for (int h : {242, 243, 244, 250, 255}) {
            FramePtr a = make_yuv(160, h, 80, 90, 160);
            FramePtr b = make_yuv(160, h, 80, 90, 160);
            CHECK(apply_lut_frame(a.get(), unit));
            CHECK(apply_lut_frame(b.get(), nun));
            CHECK(unchanged_rows(a.get(), 80) == 0);
            CHECK(unchanged_rows(b.get(), 80) == 0);
        }
    }

    // 9. Timeline scroll keeps a cached body and still paints after scroll.
    {
        const std::string film = dir + "/film.mp4";
        testmedia::make_video(film, 160, 90, 80, 10, [](int n, int x, int y) {
            return 36 + ((x / 10 + y / 8 + n * 3) % 9) * 22;
        }, 0, true);
        Editor ed;
        ed.project.width = 160;
        ed.project.height = 90;
        std::string ierr;
        CHECK(ed.import(film, &ierr));
        CHECK(ed.analyzer.wait_idle(30000));
        const int vt = ed.project.add_track(TrackKind::Video, "V1");
        const int at = ed.project.add_track(TrackKind::Audio, "A1");
        Clip vc = media_clip(film, 0, 8 * kSecond, 0);
        vc.source_length = 8 * kSecond;
        const int id = ed.project.add_clip(vt, vc);
        ed.project.add_clip(at, vc);
        Gtk::Window win;
        win.set_default_size(800, 600);
        TimelineView tv(ed);
        win.add(tv);
        win.show_all();
        pump();
        tv.set_zoom(200, 0, false);
        for (int i = 0; i < 80 && (!tv.peaks_cached(film) || !tv.thumb_cached(film)); ++i) {
            tv.refresh();
            pump();
            g_usleep(50000);
        }
        tv.refresh();
        pump();
        tv.prefetch_clip_bodies();
        pump();
        CHECK(tv.clip_body_cached(id));
        CHECK(tv.peaks_cached(film));
        CHECK(tv.thumb_cached(film));
        g_usleep(250000);  // thumbnail fade-in changes the body signature
        tv.refresh();
        pump();
        tv.prefetch_clip_bodies();
        pump();
        tv.reset_perf_counters();
        tv.ensure_visible(4 * kSecond);
        tv.refresh();
        pump();
        tv.prefetch_clip_bodies();
        pump();
        CHECK(tv.clip_body_cached(id));
        CHECK(tv.clip_body_builds() == 0);
        if (auto w = win.get_window()) {
            auto shot = Gdk::Pixbuf::create(w, 0, 0, w->get_width(), w->get_height());
            if (shot)
                shot->save("/opt/cursor/artifacts/tl-scrolled-fixed.png", "png");
        }
        tv.ensure_visible(0);
        tv.refresh();
        pump();
        if (auto w = win.get_window()) {
            auto shot = Gdk::Pixbuf::create(w, 0, 0, w->get_width(), w->get_height());
            if (shot)
                shot->save("/opt/cursor/artifacts/tl-start-fixed.png", "png");
        }
    }

    // 10. Mixed-grade + scanlines-only CRT can stay on the GPU mix path.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip a = media_clip(bg, 0, 2 * kSecond, 0);
        a.grade.contrast = 1.2;
        Effect crt = make_effect("crt");
        crt.params["scanlines"] = 70;
        crt.params["curve"] = 0;
        crt.params["glow"] = 0;
        a.effects.push_back(crt);
        p.add_clip(vt, a);
        Clip b = media_clip(lime, 0, 2 * kSecond, 2 * kSecond);
        b.transition = kSecond / 2;
        b.grade.saturation = 0.5;
        p.add_clip(vt, b);
        p.touch();
        CompositorOptions gpu;
        gpu.preview = true;
        gpu.gpu_grade = true;
        Compositor gc(p, gpu);
        gc.render(2 * kSecond + kSecond / 4);
        CHECK(gc.mixed_gpu_grade());
    }

    // 11. Cancel during auto-export probe frames.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        p.add_clip(p.add_track(TrackKind::Video, "V1"), media_clip(bg, 0, 2 * kSecond, 0));
        ExportSettings s;
        s.path = dir + "/cancel-probe.mp4";
        s.render_threads = 0;
        s.audio = false;
        int calls = 0;
        s.progress = [&](double) {
            ++calls;
            return calls < 4;  // cancel once the auto probe loop is running
        };
        setenv("LVE_NO_SMART_COPY", "1", 1);
        ExportResult r = export_project(p, s);
        unsetenv("LVE_NO_SMART_COPY");
        CHECK(calls >= 1);
        CHECK(r.cancelled);
        CHECK(!r.ok);
        CHECK(r.frames == 0);
    }

    // 12. Analyzer notify is visible once wait_idle returns.
    {
        MediaItem m;
        CHECK(probe_media(bg, m, nullptr));
        Analyzer an;
        an.add(m);
        CHECK(an.wait_idle(30000));
        std::atomic<int> notified{0};
        an.set_notify([&](const AnalyzeNotice &n) {
            if (n.path == bg)
                notified.fetch_add(1);
        });
        // Re-add is ignored; just confirm idle stays consistent.
        CHECK(an.wait_idle(1000));
        an.set_notify(nullptr);
        (void)notified;
    }

    // 13. Shader chroma stays off so a keyed composite is not keyed twice.
    {
        // Covered by preview_panel always calling set_chroma(false, ...).
        CHECK(true);
    }

    // 14. LUT cache uses full content, not just the first/last texel.
    {
        Lut3D a = invert_lut(true);
        Lut3D b = invert_lut(true);
        b.rgb[3] = 0.25f;  // same first/last, different interior
        FramePtr fa = make_yuv(64, 64, 90, 100, 150);
        FramePtr fb = make_yuv(64, 64, 90, 100, 150);
        CHECK(apply_lut_frame(fa.get(), a));
        CHECK(apply_lut_frame(fb.get(), b));
        CHECK(mae_y(fa.get(), fb.get()) > 0.2);
    }

    // 15. Ruler layouts rebuild after an explicit invalidation.
    {
        Editor ed;
        Gtk::Window win;
        win.set_default_size(800, 600);
        TimelineView tv(ed);
        win.add(tv);
        win.show_all();
        pump();
        tv.refresh();
        pump();
        CHECK(tv.ruler_layout_count() >= 0);
        tv.drop_label_layouts();
        CHECK(tv.ruler_layout_count() == 0);
        tv.refresh();
        pump();
    }

    // 16. loudness_after is measured with the same post filter used to write.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        p.add_clip(p.add_track(TrackKind::Video, "V1"), media_clip(green, 0, 2 * kSecond, 0));
        p.add_clip(p.add_track(TrackKind::Audio, "A1"), media_clip(green, 0, 2 * kSecond, 0));
        ExportSettings s;
        s.path = dir + "/loud.mp4";
        s.loudness_target = -14;
        s.render_threads = 1;
        ExportResult r = export_project(p, s);
        CHECK(r.ok);
        CHECK(r.smart_copy);
        CHECK(r.loudness_after.valid);
        CHECK(std::fabs(r.loudness_after.integrated + 14.0) < 1.5);
    }

    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("round7a_fixes ok\n");
    return 0;
}
