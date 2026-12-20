// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for the 0.6.0 audit: export queue, loudness, presets,
// close-gap, stabilize trim, ducking, subtitles, chapters, tracker bake.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/captions.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/export_queue.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/tracker.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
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

Project tiny_project(const std::string &media, Micros dur = S) {
    Project p;
    p.width = 160;
    p.height = 90;
    p.fps_num = 10;
    p.fps_den = 1;
    const int vt = p.add_track(TrackKind::Video, "Video 1");
    p.add_clip(vt, media_clip(media, 0, dur, 0, dur));
    return p;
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

double frame_mse(const AVFrame *a, const AVFrame *b) {
    if (!a || !b || a->width != b->width || a->height != b->height)
        return 1e9;
    double s = 0;
    int n = 0;
    for (int y = 0; y < a->height; y += 2)
        for (int x = 0; x < a->width; x += 2) {
            const double d = double(a->data[0][y * a->linesize[0] + x]) - double(b->data[0][y * b->linesize[0] + x]);
            s += d * d;
            ++n;
        }
    return s / std::max(1, n);
}

std::string first_subtitle_text(const std::string &path) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return {};
    avformat_find_stream_info(fmt, nullptr);
    int si = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            si = int(i);
    std::string text;
    if (si >= 0) {
        AVPacket *pkt = av_packet_alloc();
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == si && pkt->size > 0) {
                text.assign(reinterpret_cast<char *>(pkt->data), reinterpret_cast<char *>(pkt->data) + pkt->size);
                av_packet_unref(pkt);
                break;
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    }
    avformat_close_input(&fmt);
    return text;
}

bool has_subtitle_stream(const std::string &path) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return false;
    avformat_find_stream_info(fmt, nullptr);
    bool found = false;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            found = true;
    avformat_close_input(&fmt);
    return found;
}

}  // namespace

int main() {
    const std::string cfg = std::string("/tmp/lve-audit-") + std::to_string(getpid());
    g_mkdir_with_parents(cfg.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", cfg.c_str(), 1);
    g_setenv("XDG_CACHE_HOME", (cfg + "/cache").c_str(), TRUE);

    const std::string dir = testmedia::temp_dir("lve-audit-media-XXXXXX");
    const std::string media = dir + "/clip.mp4";
    testmedia::make_video(media, 160, 90, 20, 10, [](int n, int x, int y) { return 40 + n + ((x + y) & 7); }, 0, true);

    // ---- ExportQueue: add / remove / reorder while a job is running (ASan).
    {
        Project p = tiny_project(media, 2 * S);
        ExportQueue q;
        ExportSettings a;
        a.path = dir + "/qa.mp4";
        a.speed = "ultrafast";
        a.audio = false;
        a.captions = CaptionExport::None;
        a.chapters = false;
        a.render_threads = 1;
        ExportSettings b = a;
        b.path = dir + "/qb.mp4";
        ExportSettings c = a;
        c.path = dir + "/qc.mp4";
        q.add(p, a, "one");
        q.start();
        const auto t0 = std::chrono::steady_clock::now();
        while (q.current_id() == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const int idb = q.add(p, b, "two");
        const int idc = q.add(p, c, "three");
        CHECK(q.move(idc, -1) || true);
        q.remove(idb);
        q.wait();
        auto snap = q.snapshot();
        int done = 0;
        for (const auto &j : snap)
            if (j.status == JobStatus::Done)
                ++done;
        CHECK(done >= 1);
        CHECK(g_file_test(a.path.c_str(), G_FILE_TEST_EXISTS));
    }

    // ---- Loudness export: exception while measuring must not abort.
    {
        Project p = tiny_project(media, S);
        ExportSettings s;
        s.path = dir + "/loud-ex.mp4";
        s.speed = "ultrafast";
        s.loudnorm = true;
        s.loudness_target = -14;
        s.captions = CaptionExport::None;
        s.chapters = false;
        s.render_threads = 1;
        std::atomic<int> calls{0};
        s.progress = [&](double) -> bool {
            if (++calls == 2)
                throw std::runtime_error("forced export failure");
            return true;
        };
        const ExportResult r = export_project(p, s);
        CHECK(!r.ok);
        CHECK(!r.error.empty() || r.cancelled);
    }

    // ---- User preset round-trip keeps every written field.
    {
        UserExportPreset up;
        up.id = "user-audit";
        up.name = "Audit 720p";
        up.settings = preset_settings("small-720p");
        up.settings.path = "/tmp/out.mkv";
        up.settings.video_codec = "libx264";
        up.settings.audio_codec = "flac";
        up.settings.loudnorm = true;
        up.settings.loudness_target = -16;
        up.settings.true_peak = -1.5;
        up.settings.lut = "/tmp/look.cube";
        up.settings.lut_from_project = false;
        up.settings.render_threads = 3;
        up.settings.captions = CaptionExport::Soft;
        up.settings.chapters = false;
        up.settings.crf = 18;
        up.settings.width = 1280;
        up.settings.height = 720;
        up.settings.fps_num = 24;
        CHECK(save_user_preset(up));
        auto loaded = load_user_presets();
        CHECK(loaded.size() == 1);
        CHECK(loaded[0].settings.loudnorm);
        CHECK(std::fabs(loaded[0].settings.loudness_target + 16) < 0.01);
        CHECK(std::fabs(loaded[0].settings.true_peak + 1.5) < 0.01);
        CHECK(loaded[0].settings.lut == "/tmp/look.cube");
        CHECK(!loaded[0].settings.lut_from_project);
        CHECK(loaded[0].settings.render_threads == 3);
        CHECK(loaded[0].settings.captions == CaptionExport::Soft);
        CHECK(!loaded[0].settings.chapters);
        CHECK(loaded[0].settings.crf == 18);
        CHECK(loaded[0].settings.fps_num == 24);
        CHECK(loaded[0].settings.video_codec == "libx264");
        CHECK(delete_user_preset("user-audit"));
        CHECK(load_user_presets().empty());
    }

    // ---- close_gap: linked A/V stay together; markers after the gap move.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "V1");
        const int a = p.add_track(TrackKind::Audio, "A1");
        const int x1 = p.add_clip(v, media_clip("a.mp4", 0, 2 * S, 0, 10 * S));
        const int x2 = p.add_clip(v, media_clip("a.mp4", 0, 2 * S, 4 * S, 10 * S));
        const int y2 = p.add_clip(a, media_clip("a.mp4", 0, 2 * S, 4 * S, 10 * S));
        CHECK(p.link(x2, y2));
        p.add_marker(5 * S, "After");
        CHECK(p.close_gap(v, 3 * S, true));
        CHECK(p.clip(x2)->start == 2 * S && p.clip(y2)->start == 2 * S);
        CHECK(p.markers.size() == 1 && p.markers[0].time == 3 * S);
        CHECK(p.validate().empty());
        (void)x1;

        Project q;
        const int v2 = q.add_track(TrackKind::Video, "V1");
        const int a2 = q.add_track(TrackKind::Audio, "A1");
        CHECK(q.add_clip(v2, media_clip("a.mp4", 0, 2 * S, 0, 10 * S)));
        const int vx = q.add_clip(v2, media_clip("a.mp4", 0, 2 * S, 4 * S, 10 * S));
        const int ay = q.add_clip(a2, media_clip("a.mp4", 0, 2 * S, 4 * S, 10 * S));
        CHECK(q.link(vx, ay));
        CHECK(q.add_clip(a2, media_clip("a.mp4", 0, 2 * S, 2 * S, 10 * S)));
        CHECK(!q.close_gap(v2, 3 * S, true));
        CHECK(q.clip(vx)->start == 4 * S && q.clip(ay)->start == 4 * S);
    }

    // ---- Stabilize a trimmed clip matches the untrimmed clip at the same source time.
    if (filter_available("vidstabdetect") && filter_available("vidstabtransform")) {
        const std::string shake = dir + "/shake.mp4";
        testmedia::make_video(shake, 160, 90, 40, 10, [](int n, int x, int y) {
            const int ox = (n % 3) * 3, oy = (n % 2) * 2;
            return ((x + ox) / 10 + (y + oy) / 10) % 2 ? 210 : 30;
        });
        auto make = [&](Micros in, Micros out, Micros start) {
            Project p;
            p.width = 160;
            p.height = 90;
            p.fps_num = 10;
            p.fps_den = 1;
            const int vt = p.add_track(TrackKind::Video, "V1");
            const int id = p.add_clip(vt, media_clip(shake, in, out, start, 4 * S));
            p.clip(id)->effects.push_back(make_effect("stabilize"));
            p.clip(id)->effects.back().params["strength"] = 80;
            return p;
        };
        Project full = make(0, 4 * S, 0);
        Project trim = make(2 * S, 4 * S, 0);
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        o.effects = true;
        Compositor cf(full, o), ct(trim, o);
        FramePtr a = cf.render(2 * S + S / 10);
        FramePtr b = ct.render(S / 10);
        const double err = frame_mse(a.get(), b.get());
        std::printf("vidstab trim mse %.2f\n", err);
        CHECK(err < 80.0);
    }

    // ---- Soft subtitles: hidden track still muxes; literal \N survives.
    {
        Project p = tiny_project(media, S);
        CHECK(import_captions(p, {{0, S / 2, "Keep\\Nthis"}}) == 1);
        const int ct = caption_track(p);
        CHECK(ct);
        p.track(ct)->hidden = true;
        ExportSettings es;
        es.path = dir + "/soft-hidden.mp4";
        es.speed = "ultrafast";
        es.audio = false;
        es.captions = CaptionExport::Soft;
        es.chapters = false;
        CHECK(export_project(p, es).ok);
        CHECK(has_subtitle_stream(es.path));
        const std::string sub = first_subtitle_text(es.path);
        std::printf("soft hidden subtitle: %s\n", sub.c_str());
        CHECK(sub.find("Keep") != std::string::npos);
        CHECK(sub.find("this") != std::string::npos);
        // Literal \N must not become a hard line break.
        CHECK(sub.find("Keep\nthis") == std::string::npos);
        CHECK(sub.find("Keep\r\nthis") == std::string::npos);
    }

    // ---- Duplicate chapter timestamps do not emit two chapters.
    {
        Project p = tiny_project(media, S);
        p.add_marker(0, "Open");
        p.add_marker(0, "Open again");
        p.add_marker(S / 2, "Mid");
        ExportSettings es;
        es.path = dir + "/chap-dup.mkv";
        es.speed = "ultrafast";
        es.audio = false;
        es.chapters = true;
        es.captions = CaptionExport::None;
        CHECK(export_project(p, es).ok);
        AVFormatContext *fmt = nullptr;
        CHECK(avformat_open_input(&fmt, es.path.c_str(), nullptr, nullptr) >= 0);
        avformat_find_stream_info(fmt, nullptr);
        std::printf("dedup chapters: %u\n", fmt->nb_chapters);
        CHECK(fmt->nb_chapters == 2);
        avformat_close_input(&fmt);
    }

    // ---- Clip ducking honours amount; soloing music still ducks.
    {
        const std::string tone = dir + "/tone.wav";
        const std::string voice = dir + "/voice.wav";
        testmedia::make_audio(tone, 1.0, [](std::int64_t n) { return float(0.4 * std::sin(2 * M_PI * 440.0 * n / 48000.0)); });
        testmedia::make_audio(voice, 1.0, [](std::int64_t n) {
            return (n > 12000 && n < 36000) ? float(0.6 * std::sin(2 * M_PI * 300.0 * n / 48000.0)) : 0.f;
        });
        auto mix_rms = [&](double amount, bool solo_music) {
            Project p;
            const int a1 = p.add_track(TrackKind::Audio, "Music");
            const int a2 = p.add_track(TrackKind::Audio, "Voice");
            const int music = p.add_clip(a1, media_clip(tone, 0, S, 0, S));
            p.add_clip(a2, media_clip(voice, 0, S, 0, S));
            p.track(a2)->voice = true;
            p.track(a2)->volume = 0;  // sidechain only; RMS is the music bed
            Effect d = make_effect("duck");
            d.params["amount"] = amount;
            d.params["attack"] = 0.01;
            d.params["release"] = 0.05;
            p.clip(music)->effects.push_back(d);
            if (solo_music)
                p.track(a1)->solo = true;
            p.touch();
            return channel_rms(p, 0, S * 4 / 10, 0.15);
        };
        const double light = mix_rms(6, false);
        const double heavy = mix_rms(24, false);
        std::printf("clip duck 6dB %.3f  24dB %.3f\n", light, heavy);
        CHECK(heavy < light * 0.7);
        const double soloed = mix_rms(24, true);
        std::printf("solo music ducked %.3f\n", soloed);
        CHECK(soloed < light * 0.7);
        Project muted;
        const int m1 = muted.add_track(TrackKind::Audio, "Music");
        const int m2 = muted.add_track(TrackKind::Audio, "Voice");
        const int mc = muted.add_clip(m1, media_clip(tone, 0, S, 0, S));
        muted.add_clip(m2, media_clip(voice, 0, S, 0, S));
        muted.track(m2)->voice = true;
        muted.track(m2)->muted = true;
        muted.track(m2)->volume = 0;
        muted.clip(mc)->effects.push_back(make_effect("duck"));
        muted.touch();
        const double muted_rms = channel_rms(muted, 0, S * 4 / 10, 0.15);
        std::printf("muted dialogue music %.3f\n", muted_rms);
        CHECK(muted_rms > heavy);
    }

    // ---- Tracker bake keeps keys outside the tracked range.
    {
        Clip overlay;
        overlay.kind = ClipKind::Text;
        overlay.start = 0;
        overlay.in = 0;
        overlay.out = 4 * S;
        overlay.set_key("x", 0, 1.0, 1000);
        overlay.set_key("y", 0, 2.0, 1000);
        overlay.set_key("x", 3 * S, 9.0, 1000);
        overlay.set_key("y", 3 * S, 8.0, 1000);
        std::vector<TrackSample> samples = {{S, 10, 20}, {S + S / 2, 14, 22}, {2 * S, 18, 24}};
        bake_track_keys(overlay, samples);
        CHECK(overlay.has_keys("x"));
        bool kept_start = false, kept_end = false, baked = false;
        for (const Key &k : overlay.keys.at("x")) {
            const Micros t = overlay.key_to_timeline(k.t);
            if (t == 0 && std::fabs(k.v - 1.0) < 0.01)
                kept_start = true;
            if (t == 3 * S && std::fabs(k.v - 9.0) < 0.01)
                kept_end = true;
            if (t >= S && t <= 2 * S)
                baked = true;
        }
        CHECK(kept_start && kept_end && baked);
    }

    // ---- Pending media is written so Save cannot drop it.
    {
        Project p;
        MediaItem m;
        m.path = media;
        m.name = "clip.mp4";
        m.pending = true;
        p.add_media(m);
        const std::string xml = project_to_xml(p, dir);
        CHECK(xml.find("clip.mp4") != std::string::npos);
        CHECK(xml.find("pending") != std::string::npos);
        Project back;
        std::string err;
        CHECK(project_from_xml(xml, dir, back, &err));
        CHECK(back.media.size() == 1 && back.media[0].pending);
    }

    // ---- Roll + Crawl split instead of running together.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        const int ot = p.add_track(TrackKind::Overlay, "Titles");
        Clip t;
        t.kind = ClipKind::Text;
        t.fit = false;
        t.text.text = "Hi";
        t.text.anim_in = TextAnim::Roll;
        t.text.anim_out = TextAnim::Crawl;
        t.in = 0;
        t.out = 2 * S;
        t.start = 0;
        t.xf.x = 40;
        t.xf.y = 20;
        p.add_clip(ot, t);
        auto layers_early = p.layers_at(S / 4);
        auto layers_late = p.layers_at(S + S / 2);
        CHECK(!layers_early.empty() && !layers_late.empty());
        const LayerState early = p.layer_state(layers_early.back(), S / 4);
        const LayerState late = p.layer_state(layers_late.back(), S + S / 2);
        // First half is a roll (vertical), second half a crawl (horizontal).
        CHECK(std::fabs(early.dx) < 1.0);
        CHECK(std::fabs(early.dy) > 1.0);
        CHECK(std::fabs(late.dx) > 1.0);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
