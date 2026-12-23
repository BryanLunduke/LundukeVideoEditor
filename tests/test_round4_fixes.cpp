// SPDX-License-Identifier: GPL-3.0-or-later
// Round 4 audit regressions: stabilize writers and readiness, deshake
// radius, MP4 chapters, audio-only codecs, tracker cancel, optical flow.

#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/stabilize.hpp"
#include "../src/engine/tracker.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

using namespace lve;

namespace {

constexpr Micros S = kSecond;

Clip media_clip(const std::string &path, Micros in, Micros out, Micros start, Micros len) {
    Clip c;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = len;
    c.name = "clip";
    return c;
}

std::vector<std::pair<std::string, double>> chapter_marks(const std::string &path) {
    std::vector<std::pair<std::string, double>> out;
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return out;
    avformat_find_stream_info(fmt, nullptr);
    for (unsigned i = 0; i < fmt->nb_chapters; ++i) {
        AVChapter *ch = fmt->chapters[i];
        AVDictionaryEntry *e = av_dict_get(ch->metadata, "title", nullptr, 0);
        out.push_back({e && e->value ? e->value : "", ch->start * av_q2d(ch->time_base)});
    }
    avformat_close_input(&fmt);
    return out;
}

MediaItem probe(const std::string &path) {
    MediaItem m;
    std::string error;
    if (!probe_media(path, m, &error))
        std::fprintf(stderr, "probe %s: %s\n", path.c_str(), error.c_str());
    return m;
}

int parse_deshake_rx(const std::string &f) {
    const auto p = f.find("rx=");
    if (p == std::string::npos)
        return -1;
    return std::atoi(f.c_str() + p + 3);
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-round4-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);

    const std::string shake = dir + "/shake.mp4";
    testmedia::make_video(shake, 160, 90, 90, 30, [](int n, int x, int y) {
        const int ox = (n % 3) * 3, oy = (n % 2) * 2;
        return ((x + ox) / 10 + (y + oy) / 10) % 2 ? 210 : 30;
    }, 0, true);
    const std::string red = dir + "/red.mp4";
    testmedia::make_video(red, 160, 90, 40, 10, [](int, int, int) { return 180; }, 0, true);
    const std::string tone = dir + "/tone.wav";
    testmedia::make_audio(tone, 1.0, [](std::int64_t i) { return float(0.2 * std::sin(2 * M_PI * 440.0 * double(i) / 48000.0)); });

    // ---- Bug 3: deshake fallback uses a legal radius at every strength.
    {
        Clip c = media_clip(shake, 0, 2 * S, 0, 3 * S);
        for (int strength : {1, 20, 55, 80, 100}) {
            Effect e = make_effect("stabilize");
            e.params["strength"] = strength;
            c.effects = {e};
            const std::string f = video_filter(e, 1.0, 160, 90, &c, true);
            const int rx = parse_deshake_rx(f);
            std::printf("deshake strength %d filter %s rx=%d\n", strength, f.c_str(), rx);
            CHECK(!f.empty());
            CHECK(rx >= 16 && rx <= 64 && rx % 16 == 0);
        }
        stabilize_cancel_all();
        stabilize_wait_idle(15000);
    }

    // ---- Bug 3: preview compositor keeps the fallback instead of dropping effects.
    if (filter_available("deshake")) {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 30;
        const int vt = p.add_track(TrackKind::Video, "V1");
        Clip c = media_clip(shake, 0, 2 * S, 0, 3 * S);
        Effect e = make_effect("stabilize");
        e.params["strength"] = 55;
        c.effects.push_back(e);
        p.add_clip(vt, c);
        stabilize_cancel_all();
        CompositorOptions on;
        on.preview = true;
        on.effects = true;
        on.scale = 1.0;
        CompositorOptions off = on;
        off.effects = false;
        Compositor comp_on(p, on);
        Compositor comp_off(p, off);
        FramePtr a = comp_on.render(S / 2);
        FramePtr b = comp_off.render(S / 2);
        CHECK(a && b && a->width == b->width);
        long diff = 0;
        if (a && b) {
            for (int y = 0; y < a->height; ++y)
                for (int x = 0; x < a->width * 4; ++x)
                    diff += std::abs(int(a->data[0][y * a->linesize[0] + x]) - int(b->data[0][y * b->linesize[0] + x]));
        }
        std::printf("stabilize preview fallback pixel diff %ld\n", diff);
        CHECK(diff > 0);
        stabilize_cancel_all();
        stabilize_wait_idle(15000);
    }

    // ---- Bugs 2 and 9: one writer per .trf; missing file is regenerated.
    if (filter_available("vidstabdetect") && filter_available("vidstabtransform")) {
        Clip c = media_clip(shake, 0, 2 * S, 0, 3 * S);
        c.effects.push_back(make_effect("stabilize"));
        const std::string trf = stabilize_trf_path(c);
        g_unlink(trf.c_str());
        stabilize_reset_counters();
        stabilize_request(c);
        std::atomic<int> ok{0};
        std::thread t1([&] {
            if (stabilize_ensure(c))
                ++ok;
        });
        std::thread t2([&] {
            if (stabilize_ensure(c))
                ++ok;
        });
        t1.join();
        t2.join();
        CHECK(stabilize_wait_idle(20000));
        std::printf("concurrent stabilize ok=%d jobs=%d exists=%d\n", ok.load(), stabilize_jobs_started(),
                    int(g_file_test(trf.c_str(), G_FILE_TEST_EXISTS)));
        CHECK(ok.load() == 2);
        CHECK(g_file_test(trf.c_str(), G_FILE_TEST_EXISTS));
        CHECK(!g_file_test((trf + ".part").c_str(), G_FILE_TEST_EXISTS));
        CHECK(stabilize_ready(c));

        CHECK(g_unlink(trf.c_str()) == 0);
        CHECK(!g_file_test(trf.c_str(), G_FILE_TEST_EXISTS));
        CHECK(!stabilize_ready(c));
        CHECK(stabilize_ensure(c));
        CHECK(g_file_test(trf.c_str(), G_FILE_TEST_EXISTS));
        CHECK(stabilize_ready(c));
    } else {
        std::printf("vidstab not available; stabilize writer checks skipped\n");
    }

    // ---- Bug 10: concurrent flow_ensure shares one cache writer.
    if (filter_available("minterpolate")) {
        const std::string slow = dir + "/slow.mp4";
        testmedia::make_video(slow, 160, 90, 18, 12, [](int n, int x, int) { return 22 + ((x + 2 * n) & 40); });
        Clip c = media_clip(slow, 0, S, 0, 18 * S / 12);
        c.interp.motion = 2;
        flow_cancel_all();
        flow_wait_idle(5000);
        std::atomic<int> ok{0};
        std::thread t1([&] {
            if (flow_ensure(c, 30))
                ++ok;
        });
        std::thread t2([&] {
            if (flow_ensure(c, 30))
                ++ok;
        });
        t1.join();
        t2.join();
        CHECK(flow_wait_idle(30000));
        std::printf("concurrent flow ok=%d ready=%d\n", ok.load(), int(flow_ready(c, 30)));
        CHECK(ok.load() == 2);
        CHECK(flow_ready(c, 30));
    } else {
        std::printf("minterpolate not available; flow writer checks skipped\n");
    }

    // ---- Bug 7: MP4/MOV chapters have no untitled lead; times stay correct.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(red, 0, 3 * S, 0, 4 * S));
        p.add_marker(S, "Open");
        p.add_marker(2 * S, "Middle");
        for (const char *ext : {"mp4", "mov", "mkv"}) {
            ExportSettings es;
            es.path = dir + "/chap." + ext;
            es.speed = "ultrafast";
            es.audio = false;
            es.chapters = true;
            es.captions = CaptionExport::None;
            CHECK(export_project(p, es).ok);
            const auto chs = chapter_marks(es.path);
            std::printf("%s chapters %zu\n", ext, chs.size());
            bool empty = false;
            double open_t = -1, mid_t = -1;
            for (const auto &ch : chs) {
                std::printf("  '%s' @ %.3f\n", ch.first.c_str(), ch.second);
                if (ch.first.empty())
                    empty = true;
                if (ch.first == "Open")
                    open_t = ch.second;
                if (ch.first == "Middle")
                    mid_t = ch.second;
            }
            CHECK(!chs.empty());
            CHECK(!empty);
            CHECK(std::fabs(open_t - 1.0) < 0.08);
            CHECK(std::fabs(mid_t - 2.0) < 0.08);
        }
    }

    // ---- Bug 8: audio-only picks the codec from the output extension.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        const int at = p.add_track(TrackKind::Audio, "A1");
        Clip a;
        a.path = tone;
        a.in = 0;
        a.out = S;
        a.start = 0;
        a.source_length = S;
        a.name = "tone";
        p.add_clip(at, a);
        for (const char *ext : {"opus", "flac", "mp3"}) {
            ExportSettings s = preset_settings("audio-only");
            s.path = dir + "/audio." + ext;
            if (std::string(ext) == "flac" && !Writer::encoder_available("flac"))
                continue;
            if (std::string(ext) == "mp3" && !Writer::encoder_available("libmp3lame"))
                continue;
            const ExportResult r = export_project(p, s);
            std::printf("audio-only .%s ok=%d err=%s\n", ext, int(r.ok), r.error.c_str());
            CHECK(r.ok);
            if (!r.ok)
                continue;
            const MediaItem m = probe(s.path);
            CHECK(m.has_audio && !m.has_video);
        }
    }

    // ---- Bug 1: tracker stop flag cancels without a finished bake.
    {
        TrackRequest req;
        req.path = shake;
        req.clip_start = 0;
        req.clip_in = 0;
        req.clip_out = 3 * S;
        req.speed = 1;
        req.box = {20, 20, 24, 24};
        req.project_w = 160;
        req.project_h = 90;
        req.fps = 30;
        req.source_w = 160;
        req.source_h = 90;
        std::atomic<bool> stop{true};
        TrackResult tr = track_region(req, [&](double) { return !stop.load(); }, &stop);
        std::printf("tracker cancel ok=%d cancelled=%d samples=%zu\n", int(tr.ok), int(tr.cancelled), tr.samples.size());
        CHECK(tr.cancelled);
        CHECK(!tr.ok);
        CHECK(tr.samples.empty());
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    else
        std::printf("round4_fixes OK\n");
    return failures ? 1 : 0;
}
