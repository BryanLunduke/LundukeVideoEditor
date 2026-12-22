// SPDX-License-Identifier: GPL-3.0-or-later
// Round 2 audit regressions: nested cycles, nested overlaps, stabilize PTS,
// and literal ASS control sequences in soft subtitles.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/captions.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/nested.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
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

Clip nest_clip(int sequence, Micros start, Micros len) {
    Clip c;
    c.kind = ClipKind::Media;
    c.path = sequence_path(sequence);
    c.name = "nest";
    c.in = 0;
    c.out = len;
    c.start = start;
    c.source_length = 0;
    return c;
}

double mean_luma(const AVFrame *f) {
    if (!f || f->width <= 0 || f->height <= 0)
        return 0;
    double sum = 0;
    int n = 0;
    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_NV12) {
        for (int y = 0; y < f->height; y += 2)
            for (int x = 0; x < f->width; x += 2) {
                sum += f->data[0][y * f->linesize[0] + x];
                ++n;
            }
    } else if (f->format == AV_PIX_FMT_RGBA) {
        for (int y = 0; y < f->height; y += 2)
            for (int x = 0; x < f->width; x += 2) {
                const std::uint8_t *p = f->data[0] + y * f->linesize[0] + x * 4;
                sum += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
                ++n;
            }
    }
    return n ? sum / n : 0;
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

std::string first_subtitle_packet(const std::string &path) {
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

std::string mov_text_payload(const std::string &pkt) {
    // MP4 mov_text packets start with a 16-bit length, which can be 0x0d.
    if (pkt.size() >= 2)
        return pkt.substr(2);
    return pkt;
}

bool packet_has_newline(const std::string &pkt) {
    const std::string text = mov_text_payload(pkt);
    return text.find('\n') != std::string::npos || text.find('\r') != std::string::npos;
}

double export_first_luma(const std::string &path) {
    VideoSource src(path);
    const AVFrame *f = src.frame_at(0);
    return mean_luma(f);
}

Project tiny_video(const std::string &media, Micros dur = 2 * S) {
    Project p;
    p.width = 160;
    p.height = 90;
    p.fps_num = 10;
    p.fps_den = 1;
    const int vt = p.add_track(TrackKind::Video, "Video 1");
    p.add_clip(vt, media_clip(media, 0, dur, 0, dur));
    return p;
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-round2-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);

    const std::string media = dir + "/clip.mp4";
    testmedia::make_video(media, 160, 90, 30, 10, [](int n, int x, int y) { return 40 + n + ((x + y) & 7); });

    // ---- Bug 1: cyclic nested sequences fail load; runtime guard returns.
    {
        Project p;
        p.width = 64;
        p.height = 36;
        p.fps_num = 10;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        p.add_clip(v1, media_clip(media, 0, S, 0, 3 * S));
        const int s2 = p.new_sequence("Two");
        CHECK(s2 == 2);
        CHECK(p.open_sequence(s2));
        p.tracks.front().clips.push_back(nest_clip(1, 0, S));
        p.tracks.front().clips.back().id = p.next_id();
        p.set_next_id(p.next_id() + 1);
        CHECK(p.open_sequence(1));
        p.tracks.front().clips.push_back(nest_clip(2, S, S));
        p.tracks.front().clips.back().id = p.next_id();
        p.set_next_id(p.next_id() + 1);
        CHECK(!p.validate().empty());
        const std::string lve = dir + "/cycle.lve";
        std::string err;
        CHECK(!save_project(p, lve, &err));
        CHECK(err.find("cycle") != std::string::npos || err.find("cannot save") != std::string::npos);
        // A hand-written file with a cycle still fails load.
        CHECK(save_project(p, lve, &err) == false);
        {
            // Write the XML without going through save_project's validate.
            const std::string xml = project_to_xml(p, dir);
            CHECK(g_file_set_contents(lve.c_str(), xml.data(), gssize(xml.size()), nullptr));
        }
        Project loaded;
        CHECK(!load_project(lve, loaded, &err));
        CHECK(err.find("cycle") != std::string::npos || err.find("damaged") != std::string::npos);

        // Direct self-nest A→A.
        Project self;
        self.width = 64;
        self.height = 36;
        const int sv = self.add_track(TrackKind::Video, "V1");
        self.add_clip(sv, media_clip(media, 0, S, 0, 3 * S));
        self.tracks.front().clips.push_back(nest_clip(1, S, S));
        self.tracks.front().clips.back().id = self.next_id();
        self.set_next_id(self.next_id() + 1);
        CHECK(self.validate().find("cycle") != std::string::npos);

        // Runtime guard: even an in-memory cycle must not hang.
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        const auto t0 = std::chrono::steady_clock::now();
        Compositor comp(p, o);
        FramePtr f = comp.render(S + S / 10);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        CHECK(f);
        CHECK(ms < 5000);
        NestedSource nested(p, 2, o);
        const AVFrame *nf = nested.frame_at(0);
        CHECK(nf);
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        mix.seek(S + S / 10);
        FramePtr af = mix.next();
        CHECK(af);
    }

    // ---- Bug 6: overlapping clips on a stored sequence fail load.
    {
        Project p;
        p.width = 64;
        p.height = 36;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        p.add_clip(v1, media_clip(media, 0, S, 0, 3 * S));
        const int s2 = p.new_sequence("Two");
        CHECK(p.open_sequence(s2));
        Track &tr = p.tracks.front();
        Clip a = media_clip(media, 0, S, 0, 3 * S);
        a.id = p.next_id();
        p.set_next_id(p.next_id() + 1);
        Clip b = media_clip(media, 0, S, S / 2, 3 * S);
        b.id = p.next_id();
        p.set_next_id(p.next_id() + 1);
        tr.clips.push_back(a);
        tr.clips.push_back(b);
        CHECK(p.open_sequence(1));
        CHECK(!p.validate().empty());
        const std::string lve = dir + "/overlap-nested.lve";
        std::string err;
        CHECK(!save_project(p, lve, &err));
        CHECK(err.find("overlap") != std::string::npos || err.find("cannot save") != std::string::npos);
        const std::string xml = project_to_xml(p, dir);
        CHECK(g_file_set_contents(lve.c_str(), xml.data(), gssize(xml.size()), nullptr));
        Project loaded;
        CHECK(!load_project(lve, loaded, &err));
        CHECK(err.find("overlap") != std::string::npos || err.find("damaged") != std::string::npos);
    }

    // ---- Bug 2: stabilize + other layers / t>0 stays non-black and aligned.
    if (filter_available("vidstabdetect") && filter_available("vidstabtransform")) {
        const std::string shake = dir + "/shake.mp4";
        testmedia::make_video(shake, 160, 90, 40, 10, [](int n, int x, int y) {
            const int ox = (n % 3) * 3, oy = (n % 2) * 2;
            return ((x + ox) / 10 + (y + oy) / 10) % 2 ? 210 : 30;
        });
        const std::string other = dir + "/other.mp4";
        testmedia::make_video(other, 160, 90, 40, 10, [](int, int x, int y) { return 80 + ((x + y) & 15); });

        auto stab_project = [&](Micros in, Micros out) {
            Project p;
            p.width = 160;
            p.height = 90;
            p.fps_num = 10;
            p.fps_den = 1;
            const int vt = p.add_track(TrackKind::Video, "V1");
            const int id = p.add_clip(vt, media_clip(shake, in, out, 0, 4 * S));
            p.clip(id)->effects.push_back(make_effect("stabilize"));
            p.clip(id)->effects.back().params["strength"] = 80;
            return p;
        };

        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        o.effects = true;

        // Trimmed stabilize still matches the untrimmed clip at the same source time.
        {
            Project full = stab_project(0, 4 * S);
            Project trim = stab_project(S, 4 * S);
            Compositor cf(full, o), ct(trim, o);
            FramePtr a = cf.render(S + S / 10);
            FramePtr b = ct.render(S / 10);
            const double err = frame_mse(a.get(), b.get());
            std::printf("round2 vidstab trim mse %.2f luma %.1f\n", err, mean_luma(b.get()));
            CHECK(err < 80.0);
            CHECK(mean_luma(b.get()) > 24.0);
        }

        // (a) trimmed stabilized clip (in=1s) + title
        {
            Project p = stab_project(S, 3 * S);
            const int ot = p.add_track(TrackKind::Overlay, "Titles");
            Clip title;
            title.kind = ClipKind::Text;
            title.text.text = "Title";
            title.in = 0;
            title.out = 2 * S;
            title.start = 0;
            title.xf.x = 8;
            title.xf.y = 8;
            p.add_clip(ot, title);
            Compositor c(p, o);
            FramePtr f = c.render(S / 10);
            std::printf("stab+title luma %.2f\n", mean_luma(f.get()));
            CHECK(mean_luma(f.get()) > 24.0);
        }

        // (b) stabilized clip + second video track
        {
            Project p = stab_project(0, 3 * S);
            const int v2 = p.add_track(TrackKind::Video, "V2");
            Clip pip = media_clip(other, 0, 3 * S, 0, 4 * S);
            pip.fit = false;
            pip.xf.x = 80;
            pip.xf.y = 40;
            pip.xf.scale = 0.4;
            p.add_clip(v2, pip);
            Compositor c(p, o);
            FramePtr f = c.render(S / 5);
            std::printf("stab+v2 luma %.2f\n", mean_luma(f.get()));
            CHECK(mean_luma(f.get()) > 24.0);
        }

        // (c) stabilized clip rendered starting at t=0.5s
        {
            Project p = stab_project(0, 3 * S);
            Compositor c(p, o);
            FramePtr f = c.render(S / 2);
            std::printf("stab t=0.5 luma %.2f\n", mean_luma(f.get()));
            CHECK(mean_luma(f.get()) > 24.0);
        }

        // (d) In/Out export starting at t=0.5s
        {
            Project p = stab_project(0, 3 * S);
            ExportSettings es;
            es.path = dir + "/stab-inout.mp4";
            es.speed = "ultrafast";
            es.audio = false;
            es.captions = CaptionExport::None;
            es.chapters = false;
            es.start = S / 2;
            es.end = S + S / 2;
            es.render_threads = 1;
            CHECK(export_project(p, es).ok);
            const double luma = export_first_luma(es.path);
            std::printf("stab inout export luma %.2f\n", luma);
            CHECK(luma > 24.0);
        }
    } else {
        std::printf("vidstab not available; stabilize regressions skipped\n");
    }

    // ---- Bug 5: literal \N / \n / \h / braces / backslash stay literal in mov_text.
    {
        const char *samples[] = {"Keep\\Nthis", "Keep\\nthis", "Keep\\hthis", "{tag}", "a\\b"};
        for (const char *text : samples) {
            Project p = tiny_video(media, S);
            CHECK(import_captions(p, {{0, S / 2, text}}) == 1);
            ExportSettings es;
            es.path = dir + "/sub-" + std::to_string(text[0]) + std::to_string(std::strlen(text)) + ".mp4";
            es.speed = "ultrafast";
            es.audio = false;
            es.captions = CaptionExport::Soft;
            es.chapters = false;
            CHECK(export_project(p, es).ok);
            const std::string pkt = first_subtitle_packet(es.path);
            std::printf("subtitle packet for [%s]:", text);
            for (unsigned char ch : pkt)
                std::printf(" %02x", ch);
            std::printf(" | %s\n", pkt.c_str());
            CHECK(!pkt.empty());
            CHECK(!packet_has_newline(pkt));
            const std::string payload = mov_text_payload(pkt);
            CHECK(payload.find("Keep") != std::string::npos || std::strcmp(text, "Keep\\Nthis") != 0);
            if (std::strstr(text, "Keep")) {
                CHECK(payload.find("Keep") != std::string::npos);
                CHECK(payload.find("this") != std::string::npos);
            }
        }
        // The reported case: Keep\Nthis must not become a real line break.
        Project p = tiny_video(media, S);
        CHECK(import_captions(p, {{0, S / 2, "Keep\\Nthis"}}) == 1);
        ExportSettings es;
        es.path = dir + "/sub-keepn.mp4";
        es.speed = "ultrafast";
        es.audio = false;
        es.captions = CaptionExport::Soft;
        es.chapters = false;
        CHECK(export_project(p, es).ok);
        const std::string pkt = first_subtitle_packet(es.path);
        const std::string payload = mov_text_payload(pkt);
        CHECK(payload.find(char(0x0a)) == std::string::npos);
        CHECK(payload.find('\\') != std::string::npos);
        CHECK(payload.find('N') != std::string::npos);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
