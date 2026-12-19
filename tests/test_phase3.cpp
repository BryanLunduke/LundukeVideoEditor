// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3: chroma key, stabilize, denoise, CRT, blurred fill, compressor,
// pan, ducking, normalize, media-bin folders/labels/favourites, .lve round-trip.

#include "../src/editor.hpp"
#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/history.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdio>
#include <functional>
#include <vector>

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
    c.name = path;
    return c;
}

void write_yuv(const std::string &path, int w, int h, int frames, int fps,
               const std::function<void(int, int, int, int &, int &, int &)> &paint) {
    WriterOptions o;
    o.width = w;
    o.height = h;
    o.fps = AVRational{fps, 1};
    o.audio = false;
    o.x264_preset = "ultrafast";
    o.crf = 10;
    o.gop = 8;
    Writer wr(path, o);
    for (int n = 0; n < frames; ++n) {
        FramePtr f = make_frame();
        f->width = w;
        f->height = h;
        f->format = AV_PIX_FMT_YUV420P;
        av_frame_get_buffer(f.get(), 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int Y = 16, U = 128, V = 128;
                paint(n, x, y, Y, U, V);
                f->data[0][y * f->linesize[0] + x] = std::uint8_t(std::clamp(Y, 0, 255));
                if ((x & 1) == 0 && (y & 1) == 0) {
                    f->data[1][(y / 2) * f->linesize[1] + x / 2] = std::uint8_t(std::clamp(U, 0, 255));
                    f->data[2][(y / 2) * f->linesize[2] + x / 2] = std::uint8_t(std::clamp(V, 0, 255));
                }
            }
        f->pts = n;
        wr.video(f.get());
    }
    wr.finish();
}

double channel_rms(const Project &p, int ch, Micros from, double seconds) {
    AudioMixer m(p, AV_SAMPLE_FMT_FLT, 1024);
    m.seek(from);
    double sum = 0;
    long n = 0;
    const long want = long(seconds * 48000);
    while (n < want) {
        FramePtr f = m.next();
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        for (int i = 0; i < f->nb_samples && n < want; ++i, ++n)
            sum += double(d[2 * i + ch]) * d[2 * i + ch];
    }
    return std::sqrt(sum / std::max(1L, n));
}

double frame_var(const AVFrame *f) {
    double sum = 0, sq = 0;
    int n = 0;
    for (int y = 0; y < f->height; y += 2)
        for (int x = 0; x < f->width; x += 2) {
            const double v = f->data[0][y * f->linesize[0] + x];
            sum += v;
            sq += v * v;
            ++n;
        }
    const double mean = sum / std::max(1, n);
    return sq / std::max(1, n) - mean * mean;
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-phase3-XXXXXX");

    // ---- Catalog.
    CHECK(effect_info("chroma") && !effect_info("chroma")->audio);
    CHECK(effect_info("stabilize") && effect_info("vdenoise") && effect_info("crt") && effect_info("blurfill"));
    CHECK(effect_info("compress") && effect_info("compress")->audio);
    CHECK(effect_info("duck") && effect_info("duck")->audio);
    CHECK(filter_available("chromakey") || filter_available("colorkey"));
    CHECK(filter_available("deshake") || filter_available("vidstabtransform"));
    CHECK(filter_available("hqdn3d") || filter_available("nlmeans"));

    // ---- Chroma key over a lower track (preview compositor + export).
    {
        const std::string bg = dir + "/bg.mp4";
        const std::string fg = dir + "/fg.mp4";
        write_yuv(bg, 160, 90, 12, 30, [](int, int, int, int &Y, int &U, int &V) {
            Y = 80;
            U = 90;
            V = 200;  // reddish
        });
        write_yuv(fg, 160, 90, 12, 30, [](int, int x, int y, int &Y, int &U, int &V) {
            if (x > 50 && x < 110 && y > 25 && y < 65) {
                Y = 180;
                U = 128;
                V = 128;  // grey subject
            } else {
                Y = 150;
                U = 40;
                V = 30;  // green screen
            }
        });
        Project p;
        p.width = 160;
        p.height = 90;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        const int v2 = p.add_track(TrackKind::Video, "V2");
        p.add_clip(v1, media(bg, 0, S / 3, 0, S / 3));
        const int top = p.add_clip(v2, media(fg, 0, S / 3, 0, S / 3));
        p.clip(top)->effects.push_back(make_effect("chroma"));
        CHECK(p.needs_alpha(*p.clip(top)));
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        Compositor comp(p, o);
        FramePtr f = comp.render(0);
        const double edge = testmedia::luma(f.get(), 4, 40, 12, 12);
        const double mid = testmedia::luma(f.get(), 75, 40, 12, 12);
        std::printf("chroma: edge %.0f mid %.0f\n", edge, mid);
        CHECK(mid > 140);          // subject stays
        CHECK(edge < mid - 20);    // keyed green shows the lower track
        const std::string out = dir + "/chroma.mp4";
        ExportSettings es;
        es.path = out;
        es.width = 160;
        es.height = 90;
        es.fps_num = 30;
        es.render_threads = 1;
        ExportResult er = export_project(p, es);
        CHECK(er.ok);
        CHECK(er.frames > 0);
    }

    // ---- Stabilize, denoise, CRT: preview render + export smoke.
    {
        const std::string path = dir + "/shake.mp4";
        testmedia::make_video(path, 160, 90, 16, 30, [](int n, int x, int y) {
            const int ox = (n % 2) ? 6 : 0;
            return ((x + ox) / 8 + y / 8) % 2 ? 200 : 40;
        });
        Project p;
        p.width = 160;
        p.height = 90;
        const int v = p.add_track(TrackKind::Video, "V1");
        const int id = p.add_clip(v, media(path, 0, S / 2, 0, S / 2));
        p.clip(id)->effects.push_back(make_effect("stabilize"));
        p.clip(id)->effects.push_back(make_effect("vdenoise"));
        p.clip(id)->effects.push_back(make_effect("crt"));
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        Compositor comp(p, o);
        FramePtr f = comp.render(S / 10);
        CHECK(f && f->width == 160 && f->height == 90);
        // CRT scanlines: neighbouring rows should differ more than a plain frame.
        double rowdiff = 0;
        for (int y = 10; y < 80; ++y)
            rowdiff += std::fabs(testmedia::luma(f.get(), 20, y, 40, 1) - testmedia::luma(f.get(), 20, y + 1, 40, 1));
        std::printf("crt rowdiff %.1f\n", rowdiff);
        CHECK(rowdiff > 20);
        ExportSettings es;
        es.path = dir + "/fx.mp4";
        es.width = 160;
        es.height = 90;
        es.render_threads = 1;
        CHECK(export_project(p, es).ok);
    }

    // ---- Denoise reduces variance of a noisy field.
    {
        const std::string path = dir + "/noise.mp4";
        testmedia::make_video(path, 128, 72, 10, 30, [](int n, int x, int y) {
            return 80 + ((x * 13 + y * 7 + n * 3) % 47);
        });
        Project p;
        p.width = 128;
        p.height = 72;
        const int v = p.add_track(TrackKind::Video, "V1");
        const int id = p.add_clip(v, media(path, 0, S / 3, 0, S / 3));
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        double before = 0, after = 0;
        {
            Compositor c(p, o);
            before = frame_var(c.render(0).get());
        }
        Effect d = make_effect("vdenoise");
        d.params["strength"] = 90;
        d.params["temporal"] = 80;
        p.clip(id)->effects.push_back(d);
        p.touch();
        {
            Compositor c(p, o);
            after = frame_var(c.render(S / 10).get());
        }
        std::printf("denoise var %.1f -> %.1f\n", before, after);
        CHECK(after < before);
    }

    // ---- Blurred fill: portrait clip on a landscape frame, sides are not black.
    {
        const std::string path = dir + "/vert.mp4";
        testmedia::make_video(path, 90, 160, 8, 30, [](int, int, int y) { return (y < 20 || y >= 140) ? 220 : 90; });
        Project p;
        p.width = 160;
        p.height = 90;
        const int v = p.add_track(TrackKind::Video, "V1");
        const int id = p.add_clip(v, media(path, 0, S / 4, 0, S / 4));
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        {
            Compositor c(p, o);
            FramePtr f = c.render(0);
            CHECK(testmedia::luma(f.get(), 2, 40, 8, 12) < 30);  // fit: black bars
        }
        p.clip(id)->effects.push_back(make_effect("blurfill"));
        p.touch();
        {
            Compositor c(p, o);
            FramePtr f = c.render(0);
            const double side = testmedia::luma(f.get(), 2, 40, 8, 12);
            const double mid = testmedia::luma(f.get(), 76, 40, 10, 12);
            std::printf("blurfill side %.0f mid %.0f\n", side, mid);
            CHECK(side > 40);
            CHECK(mid > 50);
        }
        ExportSettings es;
        es.path = dir + "/fill.mp4";
        es.width = 160;
        es.height = 90;
        es.render_threads = 1;
        CHECK(export_project(p, es).ok);
    }

    // ---- Pan, compressor, ducking, normalize.
    {
        const std::string tone = dir + "/tone.wav";
        const std::string voice = dir + "/voice.wav";
        testmedia::make_audio(tone, 1.0, [](std::int64_t n) { return float(0.4 * std::sin(2 * M_PI * 440.0 * n / 48000.0)); });
        testmedia::make_audio(voice, 1.0, [](std::int64_t n) {
            return (n > 12000 && n < 36000) ? float(0.5 * std::sin(2 * M_PI * 300.0 * n / 48000.0)) : 0.f;
        });
        Project p;
        const int a1 = p.add_track(TrackKind::Audio, "Music");
        const int a2 = p.add_track(TrackKind::Audio, "Voice");
        const int music = p.add_clip(a1, media(tone, 0, S, 0, S));
        p.add_clip(a2, media(voice, 0, S, 0, S));
        p.clip(music)->pan = -1.0;
        p.track(a2)->muted = true;  // isolate the panned music
        p.touch();
        const double l = channel_rms(p, 0, S / 10, 0.2);
        const double r = channel_rms(p, 1, S / 10, 0.2);
        std::printf("pan L %.3f R %.3f\n", l, r);
        CHECK(l > 0.05);
        CHECK(r < l * 0.25);

        p.track(a2)->muted = false;
        p.clip(music)->pan = 0;
        p.clip(music)->effects.push_back(make_effect("compress"));
        p.touch();
        const double compressed = channel_rms(p, 0, S / 10, 0.2);
        CHECK(compressed > 0.01);

        p.track(a1)->duck = true;
        p.track(a2)->voice = true;
        p.track(a2)->volume = 0;  // still analysed for ducking, silent in the mix
        p.touch();
        const double ducked = channel_rms(p, 0, S * 4 / 10, 0.15);  // while voice is on
        const double open = channel_rms(p, 0, S / 20, 0.08);        // before voice
        std::printf("duck open %.3f ducked %.3f\n", open, ducked);
        CHECK(ducked < open * 0.85);

        const double peak = clip_audio_peak(*p.clip(music));
        CHECK(peak > 0.2 && peak < 0.6);
        const double gain = normalize_gain_for_peak(peak);
        CHECK(gain > 1.2);

        History h;
        Editor ed;
        ed.project = p;
        const double before = ed.project.clip(music)->volume;
        CHECK(ed.edit("Normalize clip", [&](Project &pr) {
            pr.clip(music)->volume = gain;
            return true;
        }));
        CHECK(std::fabs(ed.project.clip(music)->volume - gain) < 1e-9);
        ed.undo();
        CHECK(std::fabs(ed.project.clip(music)->volume - before) < 1e-9);
        ed.redo();
        CHECK(std::fabs(ed.project.clip(music)->volume - gain) < 1e-9);
        (void)h;
    }

    // ---- Media bin folders, labels, favourites, sort keys, XML.
    {
        Project p;
        MediaItem a, b, c;
        a.path = "/tmp/a.mp4";
        a.name = "Alpha";
        a.duration = 3 * S;
        a.type = MediaType::Video;
        b.path = "/tmp/b.wav";
        b.name = "Bravo";
        b.duration = 8 * S;
        b.type = MediaType::Audio;
        c.path = "/tmp/c.png";
        c.name = "Charlie";
        c.type = MediaType::Image;
        p.add_media(a);
        p.add_media(b);
        p.add_media(c);
        const int folder = p.add_folder("B-roll");
        CHECK(folder);
        CHECK(p.move_media_to_folder(a.path, folder));
        CHECK(p.set_media_label(b.path, 5));
        CHECK(p.set_media_favorite(c.path, true));
        CHECK(p.media_item(a.path)->folder == folder);
        CHECK(p.media_item(b.path)->label == 5);
        CHECK(p.media_item(c.path)->favorite);
        CHECK(project_format_needed(p) == 4);

        History h;
        h.checkpoint(p, "Rename folder");
        CHECK(p.rename_folder(folder, "A-roll"));
        CHECK(p.folder(folder)->name == "A-roll");
        CHECK(h.undo(p));
        CHECK(p.folder(folder) && p.folder(folder)->name == "B-roll");

        const std::string xml = project_to_xml(p, dir);
        CHECK(xml.find("folder=\"") != std::string::npos);
        CHECK(xml.find("<folder") != std::string::npos);
        CHECK(xml.find("favorite=\"1\"") != std::string::npos);
        Project q;
        std::string err;
        CHECK(project_from_xml(xml, dir, q, &err));
        CHECK(q.folders.size() == 1 && q.folders[0].name == "B-roll");
        CHECK(q.media_item(a.path) && q.media_item(a.path)->folder == q.folders[0].id);
        CHECK(q.media_item(b.path)->label == 5);
        CHECK(q.media_item(c.path)->favorite);

        CHECK(p.delete_folder(folder));
        CHECK(p.media_item(a.path)->folder == 0);
        CHECK(p.folders.empty());

        // Older files load with defaults.
        Project old;
        std::string oldxml = "<?xml version=\"1.0\"?><lve version=\"1\" width=\"1920\" height=\"1080\" fps=\"30/1\" "
                             "rate=\"48000\" next-id=\"2\" in=\"-1\" out=\"-1\">\n"
                             "  <media path=\"/tmp/z.mp4\" rel=\"z.mp4\" name=\"Z\" type=\"video\" duration=\"1\" "
                             "width=\"16\" height=\"9\" audio=\"0\" video=\"1\" fps=\"30\" codecs=\"\"/>\n"
                             "</lve>\n";
        CHECK(project_from_xml(oldxml, dir, old, &err));
        CHECK(old.media.size() == 1);
        CHECK(old.media[0].folder == 0 && old.media[0].label == 0 && !old.media[0].favorite);
        CHECK(old.folders.empty());
    }

    // Pan and ducking survive save/load.
    {
        Project p;
        const int a = p.add_track(TrackKind::Audio, "A1");
        Clip c = media("/tmp/t.wav", 0, S, 0, S);
        c.pan = 0.5;
        p.add_clip(a, c);
        p.track(a)->voice = true;
        p.track(a)->duck = true;
        const std::string xml = project_to_xml(p, dir);
        Project q;
        std::string err;
        CHECK(project_from_xml(xml, dir, q, &err));
        CHECK(std::fabs(q.tracks[0].clips[0].pan - 0.5) < 1e-9);
        CHECK(q.tracks[0].voice && q.tracks[0].duck);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
