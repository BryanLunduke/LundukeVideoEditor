// SPDX-License-Identifier: GPL-3.0-or-later
// Keyframes: opacity, position, zoom and volume change over a clip, the
// same in preview and export; they survive edits and saving.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdio>

using namespace lve;

namespace {

constexpr Micros S = kSecond;

Clip media(const std::string &path, Micros in, Micros out, Micros start, Micros len) {
    Clip c;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = len;
    return c;
}

double rms(const Project &p, Micros from, double seconds) {
    AudioMixer m(p, AV_SAMPLE_FMT_FLT, 1024);
    m.seek(from);
    double sum = 0;
    long n = 0;
    while (n < long(seconds * 48000)) {
        FramePtr f = m.next();
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        for (int i = 0; i < f->nb_samples && n < long(seconds * 48000); ++i, ++n)
            sum += double(d[2 * i]) * d[2 * i];
    }
    return std::sqrt(sum / std::max(1L, n));
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-keys-XXXXXX");

    // ---- Model.
    {
        Clip c = media("x.mp4", 2 * S, 6 * S, 10 * S, 20 * S);
        CHECK(c.key_value("opacity", 11 * S, 0.7) == 0.7);  // no keys: the resting value
        c.set_key("opacity", 10 * S, 0.0, 1000);
        c.set_key("opacity", 12 * S, 1.0, 1000);
        CHECK(std::fabs(c.key_value("opacity", 11 * S, 0.7) - 0.5) < 1e-9);
        CHECK(c.key_value("opacity", 9 * S, 0.7) == 0.0);   // holds before
        CHECK(c.key_value("opacity", 13 * S, 0.7) == 1.0);  // and after
        c.set_key("opacity", 12 * S + 500, 0.8, 1000);      // replaces, not adds
        CHECK(c.keys["opacity"].size() == 2 && c.keys["opacity"][1].v == 0.8);
        CHECK(c.keys["opacity"][0].t == 2 * S);  // stored in source time
        CHECK(c.key_to_timeline(c.keys["opacity"][1].t) == 12 * S);
        CHECK(c.remove_key("opacity", 12 * S, 1000));
        CHECK(!c.remove_key("opacity", 12 * S, 1000));
        CHECK(c.keys["opacity"].size() == 1);
        CHECK(c.remove_key("opacity", 10 * S, 1000) && !c.has_keys("opacity"));

        // Edits keep keys on the same moment of the footage.
        Project p;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        const int id = p.add_clip(v, media("x.mp4", 0, 4 * S, 0, 10 * S));
        Clip *cl = p.clip(id);
        cl->set_key("x", 1 * S, 0, 1000);
        cl->set_key("x", 3 * S, 200, 1000);
        // Split: both halves still draw the same line.
        const int right = p.split(id, 2 * S);
        CHECK(right);
        CHECK(std::fabs(p.clip(id)->key_value("x", 2 * S - 1, 0) - 100) < 0.1);
        CHECK(std::fabs(p.clip(right)->key_value("x", 2 * S, 0) - 100) < 0.1);
        CHECK(std::fabs(p.clip(right)->key_value("x", 3 * S, 0) - 200) < 0.1);
        // Trim the start of the right half: the key stays at 3 s.
        CHECK(p.trim_in(right, p.clip(right)->in + S / 2));
        CHECK(std::fabs(p.clip(right)->key_value("x", 3 * S, 0) - 200) < 0.1);
        // Twice as fast: the key moves with its moment (the half starts at
        // 2.5 s with 2.5 s of source; 3 s of source is 0.25 s later).
        CHECK(p.set_speed(right, 2.0, false));
        const Clip *r = p.clip(right);
        std::printf("x key now at %.3f s\n", double(r->key_to_timeline(r->keys.at("x")[1].t)) / S);
        CHECK(std::llabs(r->key_to_timeline(r->keys.at("x")[1].t) - (2 * S + 3 * S / 4)) < 1000);
        // A freeze frame holds the value of the moment it froze.
        const int f = p.freeze_frame(id, S + S / 2, S);
        CHECK(f);
        std::printf("freeze holds x = %.2f\n", p.clip(f)->key_value("x", p.clip(f)->start + S / 2, -1));
        CHECK(std::fabs(p.clip(f)->key_value("x", p.clip(f)->start + S / 2, -1) - 50) < 0.5);
        CHECK(p.validate().empty());
    }

    // Bright 16x16 picture over black (64x36 project).
    const std::string white = dir + "/white.mp4";
    testmedia::make_video(white, 64, 36, 60, 30, [](int, int, int) { return 235; });
    auto picture_project = [&](Project &p, int &clip) {
        p.width = 64;
        p.height = 36;
        p.add_track(TrackKind::Video, "Video 1");
        const int o = p.add_track(TrackKind::Overlay, "Overlay 1");
        Clip c = media(white, 0, 2 * S, 0, 2 * S);
        c.fit = false;
        c.xf.scale = 0.25;  // 16x9
        c.xf.x = 0;
        c.xf.y = 0;
        clip = p.add_clip(o, c);
    };
    CompositorOptions o;
    o.out_format = AV_PIX_FMT_YUV420P;

    // ---- Opacity.
    {
        Project p;
        int c;
        picture_project(p, c);
        p.clip(c)->set_key("opacity", 0, 0.0, 1000);
        p.clip(c)->set_key("opacity", S, 1.0, 1000);
        Compositor comp(p, o);
        const double a = testmedia::luma(comp.render(0).get(), 4, 2, 8, 4);
        const double b = testmedia::luma(comp.render(S / 2).get(), 4, 2, 8, 4);
        const double d = testmedia::luma(comp.render(S + S / 2).get(), 4, 2, 8, 4);
        std::printf("opacity keys: %.0f %.0f %.0f\n", a, b, d);
        CHECK(a < 25);
        CHECK(std::fabs(b - (16 + 235) / 2.0) < 20);
        CHECK(d > 220);
    }

    // ---- Position.
    {
        Project p;
        int c;
        picture_project(p, c);
        p.clip(c)->set_key("x", 0, 0, 1000);
        p.clip(c)->set_key("x", S, 48, 1000);
        Compositor comp(p, o);
        FramePtr f0 = comp.render(0);
        FramePtr f1 = comp.render(S);
        FramePtr fh = comp.render(S / 2);
        std::printf("position keys: left %.0f/%.0f right %.0f/%.0f middle %.0f\n", testmedia::luma(f0.get(), 2, 2, 8, 4),
                    testmedia::luma(f1.get(), 2, 2, 8, 4), testmedia::luma(f0.get(), 52, 2, 8, 4),
                    testmedia::luma(f1.get(), 52, 2, 8, 4), testmedia::luma(fh.get(), 28, 2, 8, 4));
        CHECK(testmedia::luma(f0.get(), 2, 2, 8, 4) > 220 && testmedia::luma(f0.get(), 52, 2, 8, 4) < 25);
        CHECK(testmedia::luma(f1.get(), 2, 2, 8, 4) < 25 && testmedia::luma(f1.get(), 52, 2, 8, 4) > 220);
        CHECK(testmedia::luma(fh.get(), 28, 2, 8, 4) > 220);  // half way: x = 24..40
        // Off the edge and back: no crash, just clipped.
        p.clip(c)->set_key("x", 2 * S - 100000, -40, 1000);
        p.touch();
        CHECK(comp.render(2 * S - 50000) != nullptr);
    }

    // ---- Zoom: a centred 16x9 picture grows to cover the frame.
    {
        Project p;
        int c;
        picture_project(p, c);
        p.clip(c)->xf.x = 24;
        p.clip(c)->xf.y = 14;
        p.clip(c)->set_key("scale", 0, 1.0, 1000);
        p.clip(c)->set_key("scale", S, 5.0, 1000);  // 16x8 (even sizes) to 80x40
        Compositor comp(p, o);
        const double c0 = testmedia::luma(comp.render(0).get(), 0, 0, 6, 4);
        const double c1 = testmedia::luma(comp.render(S).get(), 0, 0, 6, 4);
        const double m0 = testmedia::luma(comp.render(0).get(), 28, 16, 8, 4);
        std::printf("zoom keys: corner %.0f -> %.0f, centre %.0f\n", c0, c1, m0);
        CHECK(c0 < 25 && c1 > 220 && m0 > 220);
        const int before = comp.graphs_built();
        for (int k = 0; k < 30; ++k)
            comp.render(S * k / 30);
        std::printf("graphs for a 1 s zoom: %d\n", comp.graphs_built() - before);
    }

    // ---- Live zoom (review-1 P5): a zooming video layer is resized with
    // commands on one graph, and every frame matches a graph built at that
    // zoom. Base layer (Ken Burns on the main track) and a picture-in-picture.
    {
        const std::string vid = dir + "/zoom.mp4";
        testmedia::make_video(vid, 128, 72, 30, 30, [](int n, int x, int y) { return (x * 3 + y * 5 + n * 7) % 256; });
        for (int pip = 0; pip < 2; ++pip) {
            Project p;
            p.width = 128;
            p.height = 72;
            const int v = p.add_track(TrackKind::Video, "Video 1");
            const int ov = p.add_track(TrackKind::Overlay, "Overlay 1");
            Clip m = media(vid, 0, S, 0, S);
            if (pip) {
                m.fit = false;
                m.xf.scale = 0.5;
                m.xf.x = 20;
                m.xf.y = 10;
            }
            const int c = p.add_clip(pip ? ov : v, m);
            p.clip(c)->set_key("scale", 0, 0.6, 1000);
            p.clip(c)->set_key("scale", S, 1.8, 1000);
            Compositor live(p, o);
            double worst = 0;
            for (int k = 0; k < 30; ++k) {
                const Micros t = p.frame_time(k);
                FramePtr a = live.render(t);
                Compositor fresh(p, o);
                FramePtr b = fresh.render(t);
                CHECK(a && b && a->width == b->width && a->height == b->height);
                if (!a || !b)
                    continue;
                double sum = 0;
                for (int y = 0; y < a->height; ++y)
                    for (int x = 0; x < a->width; ++x)
                        sum += std::abs(int(a->data[0][y * a->linesize[0] + x]) - int(b->data[0][y * b->linesize[0] + x]));
                worst = std::max(worst, sum / (a->width * a->height));
            }
            std::printf("live zoom (%s): %d graphs for 30 frames, worst mean luma diff %.3f\n", pip ? "pip" : "base",
                        live.graphs_built(), worst);
            CHECK(live.graphs_built() <= 2);
            CHECK(worst < 1.0);
        }
        g_remove(vid.c_str());
    }

    // ---- Volume.
    const std::string wav = dir + "/tone.wav";
    testmedia::make_audio(wav, 2.0, [](std::int64_t i) { return float(0.5 * std::sin(2 * M_PI * 440 * i / 48000.0)); });
    {
        Project p;
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        const int c = p.add_clip(a, media(wav, 0, 2 * S, 0, 2 * S));
        p.clip(c)->set_key("volume", 0, 0.0, 1000);
        p.clip(c)->set_key("volume", S, 1.0, 1000);
        const double r0 = rms(p, S / 10, 0.1);       // about 15 %
        const double r1 = rms(p, S + S / 4, 0.25);   // full
        const double full = 0.5 / std::sqrt(2.0);
        std::printf("volume keys: %.3f %.3f (full %.3f)\n", r0, r1, full);
        CHECK(std::fabs(r1 - full) < 0.02);
        CHECK(std::fabs(r0 - 0.15 * full) < 0.03);
    }

    // ---- File and a real export.
    {
        Project p;
        int c;
        picture_project(p, c);
        const std::string x0 = project_to_xml(p, dir);
        CHECK(x0.find("version=\"1\"") != std::string::npos);
        p.clip(c)->set_key("x", 0, 0, 1000);
        p.clip(c)->set_key("x", S, 48, 1000);
        p.clip(c)->set_key("scale", S, 1.5, 1000);
        const std::string x = project_to_xml(p, dir);
        CHECK(x.find("version=\"2\"") != std::string::npos);
        Project q;
        std::string err;
        CHECK(project_from_xml(x, dir, q, &err));
        CHECK(q.clip(c)->keys == p.clip(c)->keys);
        // Unknown properties from a newer file are skipped, not fatal.
        std::string y = x;
        y.replace(y.find("<key p=\"x\""), 10, "<key p=\"zz\"");
        Project q2;
        CHECK(project_from_xml(y, dir, q2, &err));
        CHECK(q2.clip(c) && !q2.clip(c)->has_keys("zz"));

        ExportSettings es;
        es.path = dir + "/keys.mp4";
        es.speed = "ultrafast";
        const ExportResult r = export_project(p, es);
        CHECK(r.ok);
        std::printf("export with keyframes: %ld frames, %d graphs\n", r.frames, r.graphs_built);
        CHECK(r.frames == 60);
        g_remove(es.path.c_str());
    }

    g_remove(white.c_str());
    g_remove(wav.c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
