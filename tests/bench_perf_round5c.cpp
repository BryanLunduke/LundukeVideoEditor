// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 5C export and probe timings (run by hand).
#include "../src/engine/captions.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/writer.hpp"
#include "media_util.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" {
#include <libavformat/avformat.h>
}

using namespace lve;
using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

static bool uncached_keyframe_at(const std::string &path, Micros t) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return false;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    AVStream *st = fmt->streams[vs];
    std::int64_t ts = av_rescale_q(t, AVRational{1, 1000000}, st->time_base);
    if (st->start_time != AV_NOPTS_VALUE)
        ts += st->start_time;
    av_seek_frame(fmt, vs, ts, AVSEEK_FLAG_BACKWARD);
    AVPacket *pkt = av_packet_alloc();
    bool key = t <= 1000;
    for (int n = 0; n < 400 && av_read_frame(fmt, pkt) >= 0; ++n) {
        if (pkt->stream_index == vs && pkt->pts != AV_NOPTS_VALUE) {
            Micros pt = av_rescale_q(pkt->pts, st->time_base, AVRational{1, 1000000});
            if (st->start_time != AV_NOPTS_VALUE)
                pt -= av_rescale_q(st->start_time, st->time_base, AVRational{1, 1000000});
            if (pt + 2000 >= t && (pkt->flags & AV_PKT_FLAG_KEY))
                key = std::llabs(pt - t) <= 40000;
            if (pt > t + 40000)
                break;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
    return key;
}

static void make_clip(const std::string &path, int w, int h, int frames, int fps, const std::string &vcodec,
                      AVPixelFormat pix, int gop, bool audio) {
    WriterOptions o;
    o.width = w;
    o.height = h;
    o.fps = AVRational{fps, 1};
    o.audio = audio;
    o.video_codec = vcodec;
    o.x264_preset = "ultrafast";
    o.crf = 18;
    o.gop = gop;
    o.pix_fmt = pix;
    if (vcodec == "prores_ks") {
        o.profile = "standard";
        o.audio = false;
    }
    Writer wr(path, o);
    const bool ten = pix == AV_PIX_FMT_YUV422P10LE;
    for (int n = 0; n < frames; ++n) {
        FramePtr f = make_frame();
        f->width = w;
        f->height = h;
        f->format = pix;
        av_frame_get_buffer(f.get(), 0);
        for (int y = 0; y < h; ++y) {
            if (!ten) {
                for (int x = 0; x < w; ++x)
                    f->data[0][y * f->linesize[0] + x] = std::uint8_t(30 + ((x + 3 * n + y) & 63));
            } else {
                auto *row = reinterpret_cast<std::uint16_t *>(f->data[0] + y * f->linesize[0]);
                for (int x = 0; x < w; ++x)
                    row[x] = std::uint16_t((30 + ((x + 3 * n + y) & 63)) << 2);
            }
        }
        const int ch = ten ? h : h / 2;
        for (int p = 1; p < 3; ++p) {
            if (!ten) {
                for (int y = 0; y < ch; ++y)
                    std::memset(f->data[p] + y * f->linesize[p], 128, std::size_t(w / 2));
            } else {
                for (int y = 0; y < ch; ++y) {
                    auto *row = reinterpret_cast<std::uint16_t *>(f->data[p] + y * f->linesize[p]);
                    for (int x = 0; x < w / 2; ++x)
                        row[x] = 512;
                }
            }
        }
        f->pts = n;
        wr.video(f.get());
    }
    if (audio && wr.has_audio()) {
        const int fs = wr.audio_frame_size();
        const std::int64_t total = std::int64_t(frames) * 48000 / fps;
        for (std::int64_t s = 0; s < total; s += fs) {
            FramePtr a = make_frame();
            a->nb_samples = fs;
            a->format = wr.audio_format();
            a->sample_rate = 48000;
            AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&a->ch_layout, &st);
            av_frame_get_buffer(a.get(), 0);
            for (int i = 0; i < fs; ++i) {
                const float v = float(0.4 * std::sin(2 * M_PI * 440.0 * double(s + i) / 48000.0));
                if (a->format == AV_SAMPLE_FMT_FLTP) {
                    reinterpret_cast<float *>(a->extended_data[0])[i] = v;
                    reinterpret_cast<float *>(a->extended_data[1])[i] = v;
                } else {
                    reinterpret_cast<float *>(a->data[0])[2 * i] = v;
                    reinterpret_cast<float *>(a->data[0])[2 * i + 1] = v;
                }
            }
            a->pts = s;
            wr.audio(a.get());
        }
    }
    wr.finish();
}

static Project one_clip(const std::string &path, int w, int h, int frames, int fps, bool audio) {
    Project p;
    p.width = w;
    p.height = h;
    p.fps_num = fps;
    const int v = p.add_track(TrackKind::Video, "V1");
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.name = "clip";
    c.in = 0;
    c.out = p.frame_time(frames);
    p.add_clip(v, c);
    if (audio) {
        const int a = p.add_track(TrackKind::Audio, "A1");
        Clip ac = c;
        p.add_clip(a, ac);
    }
    return p;
}

static void report(const char *name, const ExportResult &r) {
    const double fps = r.wall_seconds > 0 ? r.frames / r.wall_seconds : 0;
    std::printf("%-42s ok=%d smart=%d partial=%d audio_copy=%d frames=%ld wall=%.3fs fps=%.1f codec=%s\n", name,
                int(r.ok), int(r.smart_copy), int(r.partial_smart), int(r.audio_copy), r.frames, r.wall_seconds, fps,
                r.video_codec.c_str());
}

int main() {
    const std::string dir = testmedia::temp_dir("lve-bench5c-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const int W = 1920, H = 1080, FPS = 30, FRAMES = 240;
    const std::string h264 = dir + "/h264.mp4";
    std::printf("making 8s 1080p30 H.264+AAC...\n");
    make_clip(h264, W, H, FRAMES, FPS, "libx264", AV_PIX_FMT_YUV420P, 30, true);
    Project full = one_clip(h264, W, H, FRAMES, FPS, true);

    {
        Project p = full;
        p.tracks[0].clips[0].in = p.frame_time(7);
        p.tracks[0].clips[0].out = p.frame_time(217);
        p.tracks[1].clips[0].in = p.frame_time(7);
        p.tracks[1].clips[0].out = p.frame_time(217);
        ExportSettings es;
        es.path = dir + "/midgop.mp4";
        es.loudnorm = false;
        es.captions = CaptionExport::None;
        es.chapters = false;
        es.speed = "veryfast";
        report("mid-GOP trim export", export_project(p, es));
    }
    {
        Project p = full;
        import_captions(p, {{p.frame_time(30), p.frame_time(90), "Hello 5C"}});
        p.add_marker(p.frame_time(45), "Mid");
        ExportSettings es;
        es.path = dir + "/inout-soft.mp4";
        es.loudnorm = false;
        es.captions = CaptionExport::Soft;
        es.chapters = true;
        es.start = p.frame_time(15);
        es.end = p.frame_time(200);
        es.speed = "veryfast";
        report("In/Out + soft subs + chapters", export_project(p, es));
    }
    {
        ExportSettings es;
        es.path = dir + "/aac-copy.mp4";
        es.loudnorm = false;
        es.captions = CaptionExport::None;
        es.chapters = false;
        es.speed = "veryfast";
        report("untouched AAC + H.264 copy", export_project(full, es));
    }
    if (Writer::encoder_available("libx265")) {
        const std::string hevc = dir + "/hevc.mp4";
        std::printf("making 8s 1080p30 HEVC...\n");
        make_clip(hevc, W, H, FRAMES, FPS, "libx265", AV_PIX_FMT_YUV420P, 30, true);
        Project p = one_clip(hevc, W, H, FRAMES, FPS, true);
        ExportSettings es;
        es.path = dir + "/hevc-out.mp4";
        es.video_codec = "libx265";
        es.loudnorm = false;
        es.captions = CaptionExport::None;
        es.chapters = false;
        es.speed = "ultrafast";
        report("HEVC export", export_project(p, es));
    }
    if (Writer::encoder_available("prores_ks")) {
        const std::string mov = dir + "/prores.mov";
        std::printf("making 8s 1080p30 ProRes...\n");
        make_clip(mov, W, H, FRAMES, FPS, "prores_ks", AV_PIX_FMT_YUV422P10LE, 1, false);
        Project p = one_clip(mov, W, H, FRAMES, FPS, false);
        p.precision = 10;
        ExportSettings es;
        es.path = dir + "/prores-out.mov";
        es.video_codec = "prores_ks";
        es.profile = "standard";
        es.pix_fmt = "yuv422p10le";
        es.audio = false;
        es.loudnorm = false;
        es.captions = CaptionExport::None;
        es.chapters = false;
        report("ProRes export", export_project(p, es));
    }
    {
        const int N = 40;
        auto a = Clock::now();
        int hits = 0;
        for (int i = 0; i < N; ++i)
            hits += uncached_keyframe_at(h264, Micros(i) * 33333);
        std::printf("uncached keyframe_at x%d  %.2f ms  hits=%d\n", N, ms(a, Clock::now()), hits);
        clear_source_probe_cache();
        cached_keyframe_at(h264, 0);
        a = Clock::now();
        hits = 0;
        for (int i = 0; i < N; ++i)
            hits += cached_keyframe_at(h264, Micros(i) * 33333);
        std::printf("cached keyframe_at x%d    %.2f ms  hits=%d\n", N, ms(a, Clock::now()), hits);
    }
    return 0;
}
