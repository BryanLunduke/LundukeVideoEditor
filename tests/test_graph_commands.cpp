// SPDX-License-Identifier: GPL-3.0-or-later
// Perf round 1, item 4: after an edit that only changes values, the graph
// is kept and the values sent as filter commands; the picture is the same
// as a freshly built graph's. A still is used so the decoder cannot add noise.
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/timeline.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"

#include <cairo.h>
#include <glib.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

using namespace lve;

static int max_diff(const AVFrame *a, const AVFrame *b) {
    int m = 0;
    for (int p = 0; p < 3; ++p) {
        const int w = p ? a->width / 2 : a->width, h = p ? a->height / 2 : a->height;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                m = std::max(m, std::abs(int(a->data[p][std::ptrdiff_t(y) * a->linesize[p] + x]) -
                                         int(b->data[p][std::ptrdiff_t(y) * b->linesize[p] + x])));
    }
    return m;
}

int main() {
    gchar *td = g_dir_make_tmp("lve-gcmd-XXXXXX", nullptr);
    const std::string dir = td;
    g_free(td);
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string png = dir + "/still.png";
    {
        cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 640, 360);
        cairo_t *cr = cairo_create(s);
        cairo_set_source_rgb(cr, 0.2, 0.5, 0.8);
        cairo_paint(cr);
        cairo_set_source_rgb(cr, 0.9, 0.3, 0.1);
        cairo_rectangle(cr, 80, 60, 200, 140);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.1, 0.9, 0.4);
        cairo_arc(cr, 420, 200, 80, 0, 6.28);
        cairo_fill(cr);
        cairo_destroy(cr);
        cairo_surface_write_to_png(s, png.c_str());
        cairo_surface_destroy(s);
    }
    Project p;
    p.width = 640;
    p.height = 360;
    p.fps_num = 30;
    p.fps_den = 1;
    Track &tr = p.tracks.emplace_back();
    tr.kind = TrackKind::Video;
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Image;
    c.path = png;
    c.start = 0;
    c.in = 0;
    c.out = 4 * kSecond;
    for (const char *fx : {"brightness", "colour", "blur", "sepia", "vignette", "bw"})
        c.effects.push_back(make_effect(fx));
    auto set = [&](const char *type, const char *key, double v) {
        for (auto &e : c.effects)
            if (e.type == type)
                e.params[key] = v;
    };
    set("brightness", "brightness", 10);
    set("colour", "warmth", 20);
    set("colour", "saturation", 120);
    set("blur", "amount", 2);
    set("sepia", "amount", 30);
    set("vignette", "strength", 40);
    set("bw", "amount", 10);
    tr.clips.push_back(c);
    p.touch();
    Clip *clip = &p.tracks.front().clips.front();

    CompositorOptions o;
    o.out_format = AV_PIX_FMT_YUV420P;
    Compositor live(p, o);
    const Micros t = kSecond / 2;
    live.render(t);
    {
        Compositor f1(p, o), f2(p, o);
        FramePtr a = f1.render(t), b = f2.render(t);
        std::printf("baseline: fresh vs fresh %d\n", max_diff(a.get(), b.get()));
        CHECK(max_diff(a.get(), b.get()) == 0);
    }
    const int built0 = live.graphs_built();

    struct Edit {
        const char *what;
        std::function<void()> apply;
    };
    const Edit edits[] = {
        {"brightness", [&] { set("brightness", "brightness", 25); }},
        {"warmth", [&] { set("colour", "warmth", -15); }},
        {"saturation", [&] { set("colour", "saturation", 80); }},
        {"blur", [&] { set("blur", "amount", 4); }},
        {"sepia", [&] { set("sepia", "amount", 60); }},
        {"vignette", [&] { set("vignette", "strength", 70); }},
        {"bw", [&] { set("bw", "amount", 50); }},
    };
    int worst = 0, kept = 0;
    for (const auto &e : edits) {
        Compositor one(p, o);
        one.render(t);
        e.apply();
        p.touch();
        const int r0 = one.graphs_retargeted();
        FramePtr a = one.render(t);
        Compositor fresh(p, o);
        FramePtr b = fresh.render(t);
        const int d = max_diff(a.get(), b.get());
        worst = std::max(worst, d);
        const bool cmd = one.graphs_retargeted() > r0;
        kept += cmd;
        std::printf("%-10s commands %s, max difference %d\n", e.what, cmd ? "yes" : "no ", d);
        CHECK(d <= 1);
        CHECK(cmd);
    }
    // All the edits in a row on one graph.
    for (const auto &e : edits) {
        e.apply();
        p.touch();
        FramePtr a = live.render(t);
        Compositor fresh(p, o);
        FramePtr b = fresh.render(t);
        CHECK(max_diff(a.get(), b.get()) <= 1);
    }
    std::printf("graphs built after the first: %d, kept with commands: %d (single edits %d)\n",
                live.graphs_built() - built0, live.graphs_retargeted(), kept);
    CHECK(live.graphs_retargeted() >= 3 && kept == 7);
    // Item 5: a zooming video clip with effects keeps one graph (the zoom
    // follows with commands) and matches a graph built at each zoom.
    {
        const std::string vid = dir + "/zoom.mp4";
        WriterOptions wo;
        wo.width = 640;
        wo.height = 360;
        wo.fps = AVRational{30, 1};
        wo.audio = false;
        wo.crf = 10;
        Writer wr(vid, wo);
        for (int n = 0; n < 60; ++n) {
            FramePtr f = make_frame();
            f->width = 640;
            f->height = 360;
            f->format = AV_PIX_FMT_YUV420P;
            av_frame_get_buffer(f.get(), 0);
            for (int y = 0; y < 360; ++y)
                for (int x = 0; x < 640; ++x)
                    f->data[0][y * f->linesize[0] + x] = std::uint8_t(40 + ((x / 20 + y / 20 + n) % 2) * 150);
            for (int pl = 1; pl < 3; ++pl)
                for (int y = 0; y < 180; ++y)
                    std::memset(f->data[pl] + y * f->linesize[pl], 128, 320);
            f->pts = n;
            wr.video(f.get());
        }
        wr.finish();
        Project q;
        q.width = 640;
        q.height = 360;
        q.fps_num = 30;
        q.fps_den = 1;
        Track &vt = q.tracks.emplace_back();
        vt.kind = TrackKind::Video;
        Clip z;
        z.id = 1;
        z.kind = ClipKind::Media;
        z.path = vid;
        z.in = 0;
        z.out = 2 * kSecond;
        z.keys["scale"] = {Key{0, 1.0}, Key{2 * kSecond, 1.6}};
        z.effects.push_back(make_effect("sepia"));
        z.effects.back().params["amount"] = 50;
        z.effects.push_back(make_effect("blur"));
        z.effects.back().params["amount"] = 2;
        vt.clips.push_back(z);
        q.touch();
        CompositorOptions zo;
        zo.out_format = AV_PIX_FMT_YUV420P;
        Compositor seq(q, zo);
        int zworst = 0;
        for (int n = 0; n < 60; n += 3) {
            const Micros zt = n * kSecond / 30;
            FramePtr a = seq.render(zt);
            Compositor fresh(q, zo);
            FramePtr b = fresh.render(zt);
            int m = 0;
            for (int y = 0; y < 360; ++y)
                for (int x = 0; x < 640; ++x)
                    m = std::max(m, std::abs(int(a->data[0][y * a->linesize[0] + x]) - int(b->data[0][y * b->linesize[0] + x])));
            zworst = std::max(zworst, m);
        }
        std::printf("zoom with effects: %d graph(s) built for 20 zoom steps, luma max difference %d\n",
                    seq.graphs_built(), zworst);
        CHECK(seq.graphs_built() == 1);
        CHECK(zworst <= 2);
    }
    // Item 6: a still without effects is converted once outside the graph;
    // the picture is what the graph's own conversion gave, at any opacity.
    {
        Project s;
        s.width = 640;
        s.height = 360;
        s.fps_num = 30;
        s.fps_den = 1;
        Track &st = s.tracks.emplace_back();
        st.kind = TrackKind::Video;
        Clip k;
        k.id = 1;
        k.kind = ClipKind::Image;
        k.path = png;
        k.in = 0;
        k.out = 2 * kSecond;
        k.keys["opacity"] = {Key{kSecond / 2, 1.0}, Key{kSecond, 0.4}};
        st.clips.push_back(k);
        s.touch();
        CompositorOptions so;
        so.out_format = AV_PIX_FMT_YUV420P;
        Compositor pre(s, so);
        g_setenv("LVE_NO_STILL_PRECONVERT", "1", TRUE);
        Compositor old(s, so);
        g_unsetenv("LVE_NO_STILL_PRECONVERT");
        int sworst = 0;
        for (int n = 0; n < 45; n += 4) {
            const Micros zt = n * kSecond / 30;
            FramePtr a = pre.render(zt), b = old.render(zt);
            sworst = std::max(sworst, max_diff(a.get(), b.get()));
        }
        std::printf("still converted once vs in the graph: max difference %d\n", sworst);
        CHECK(sworst == 0);
    }
    std::printf("graph_commands OK (worst %d)\n", worst);
    return 0;
}
