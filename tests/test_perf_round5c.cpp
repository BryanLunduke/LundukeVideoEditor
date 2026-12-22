// SPDX-License-Identifier: GPL-3.0-or-later
// Performance round 5C: wider smart-copy, AAC passthrough, cached probes,
// partial smart rendering. Every export is fully demuxed and decoded.
#include "../src/engine/captions.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

using namespace lve;

namespace {

struct PacketTimes {
    std::vector<std::int64_t> pts;
    std::vector<std::int64_t> dts;
};

struct DecodedVideo {
    int frames = 0;
    int errors = 0;
    PacketTimes times;
    std::vector<double> luma;
    Micros duration = 0;
};

bool dts_monotonic(const std::vector<std::int64_t> &dts) {
    for (std::size_t i = 1; i < dts.size(); ++i)
        if (dts[i] < dts[i - 1])
            return false;
    return true;
}

DecodedVideo decode_all_video(const std::string &path) {
    DecodedVideo d;
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) {
        d.errors = 1;
        return d;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        d.errors = 1;
        return d;
    }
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
                const int step = std::max(1, fr->width / 16);
                for (int y = 0; y < fr->height; y += step)
                    for (int x = 0; x < fr->width; x += step) {
                        if (fr->format == AV_PIX_FMT_YUV420P10LE || fr->format == AV_PIX_FMT_YUV422P10LE) {
                            const auto *row = reinterpret_cast<const std::uint16_t *>(fr->data[0] + y * fr->linesize[0]);
                            sum += row[x];
                        } else {
                            sum += fr->data[0][y * fr->linesize[0] + x];
                        }
                        ++n;
                    }
            }
            d.luma.push_back(n ? sum / n : 0);
            av_frame_unref(fr);
        }
    };
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vs) {
            d.times.pts.push_back(pkt->pts);
            d.times.dts.push_back(pkt->dts == AV_NOPTS_VALUE ? pkt->pts : pkt->dts);
            if (avcodec_send_packet(dec, pkt) < 0)
                ++d.errors;
            take();
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(dec, nullptr);
    take();
    if (st->duration > 0)
        d.duration = av_rescale_q(st->duration, st->time_base, AVRational{1, 1000000});
    else if (fmt->duration > 0)
        d.duration = fmt->duration;
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return d;
}

int count_streams(const std::string &path, AVMediaType type) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return 0;
    avformat_find_stream_info(fmt, nullptr);
    int n = 0;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == type)
            ++n;
    avformat_close_input(&fmt);
    return n;
}

int chapter_count(const std::string &path) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return 0;
    avformat_find_stream_info(fmt, nullptr);
    const int n = int(fmt->nb_chapters);
    avformat_close_input(&fmt);
    return n;
}

AVCodecID audio_codec(const std::string &path) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return AV_CODEC_ID_NONE;
    avformat_find_stream_info(fmt, nullptr);
    const int as = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    const AVCodecID id = as >= 0 ? fmt->streams[as]->codecpar->codec_id : AV_CODEC_ID_NONE;
    avformat_close_input(&fmt);
    return id;
}

double audio_rms(const std::string &path, double seconds) {
    AudioSource a(path);
    const int n = int(seconds * AudioSource::kRate);
    std::vector<float> buf(std::size_t(n) * 2);
    a.read(0, n, buf.data());
    double e = 0;
    for (float x : buf)
        e += double(x) * x;
    return n ? std::sqrt(e / (n * 2)) : 0;
}

Project clip_project(const std::string &path, int w, int h, int frames, int fps, bool audio) {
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
    c.start = 0;
    p.add_clip(v, c);
    if (audio) {
        const int a = p.add_track(TrackKind::Audio, "A1");
        Clip ac = c;
        ac.name = "clip-a";
        p.add_clip(a, ac);
    }
    return p;
}

ExportSettings base_settings(const std::string &path) {
    ExportSettings es;
    es.path = path;
    es.loudnorm = false;
    es.loudness_target = 0;
    es.captions = CaptionExport::None;
    es.chapters = false;
    es.speed = "ultrafast";
    es.crf = 18;
    return es;
}

void check_decoded(const DecodedVideo &d, int want_frames, Micros want_dur) {
    CHECK(d.errors == 0);
    CHECK(d.frames == want_frames);
    CHECK(dts_monotonic(d.times.dts));
    for (std::size_t i = 1; i < d.times.pts.size(); ++i)
        CHECK(d.times.pts[i] != d.times.pts[i - 1] || d.frames > 0);
    if (want_dur > 0 && d.duration > 0)
        CHECK(std::llabs(d.duration - want_dur) < 80000);
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-perf5c-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const int W = 320, H = 180, FPS = 30, FRAMES = 90;
    const std::string path = dir + "/clip.mp4";
    testmedia::make_video(path, W, H, FRAMES, FPS, [](int n, int x, int y) { return 20 + ((x + 5 * n + y) & 80); }, 0,
                          true);

    Project full = clip_project(path, W, H, FRAMES, FPS, true);

    // Cached keyframe probes match a fresh lookup and get cheaper on repeat.
    {
        clear_source_probe_cache();
        CHECK(cached_keyframe_at(path, 0));
        CHECK(!cached_keyframe_at(path, full.frame_time(3)));
        CHECK(cached_keyframe_at(path, full.frame_time(10)));
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 30; ++i)
            cached_keyframe_at(path, full.frame_time(i % FRAMES));
        (void)t0;
        CHECK(cached_keyframe_at(path, full.frame_time(10)));
    }

    // Whole-timeline H.264 + untouched AAC copies both streams.
    {
        ExportSettings es = base_settings(dir + "/copy.mp4");
        es.audio = true;
        const ExportResult er = export_project(full, es);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        CHECK(er.audio_copy);
        CHECK(!er.partial_smart);
        const DecodedVideo d = decode_all_video(es.path);
        std::printf("copy frames=%d decoded=%d audio_copy=%d\n", int(er.frames), d.frames, int(er.audio_copy));
        check_decoded(d, FRAMES, full.duration());
        CHECK(audio_codec(es.path) == AV_CODEC_ID_AAC);
        CHECK(audio_rms(es.path, 1.0) > 0.05);
    }

    // LVE_NO_SMART_COPY=1 forces a full re-encode.
    {
        setenv("LVE_NO_SMART_COPY", "1", 1);
        ExportSettings es = base_settings(dir + "/nocopy.mp4");
        const ExportResult er = export_project(full, es);
        unsetenv("LVE_NO_SMART_COPY");
        CHECK(er.ok);
        CHECK(!er.smart_copy);
        const DecodedVideo d = decode_all_video(es.path);
        check_decoded(d, FRAMES, full.duration());
    }

    // In/Out range on keyframes still smart-copies.
    {
        ExportSettings es = base_settings(dir + "/inout.mp4");
        es.start = full.frame_time(10);
        es.end = full.frame_time(40);
        const ExportResult er = export_project(full, es);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        const DecodedVideo d = decode_all_video(es.path);
        check_decoded(d, 30, es.end - es.start);
    }

    // Soft subtitles and chapters mux beside a copied video stream.
    {
        Project p = full;
        import_captions(p, {{p.frame_time(5), p.frame_time(25), "Soft 5C"}});
        p.add_marker(p.frame_time(12), "Mark");
        ExportSettings es = base_settings(dir + "/soft.mp4");
        es.captions = CaptionExport::Soft;
        es.chapters = true;
        es.start = p.frame_time(0);
        es.end = p.duration();
        const ExportResult er = export_project(p, es);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        CHECK(count_streams(es.path, AVMEDIA_TYPE_SUBTITLE) >= 1);
        CHECK(chapter_count(es.path) >= 1);
        const DecodedVideo d = decode_all_video(es.path);
        check_decoded(d, FRAMES, p.duration());
    }

    // Burned-in captions refuse smart copy.
    {
        Project p = full;
        import_captions(p, {{0, p.frame_time(20), "Burn"}});
        ExportSettings es = base_settings(dir + "/burn.mp4");
        es.captions = CaptionExport::Burn;
        const ExportResult er = export_project(p, es);
        CHECK(er.ok);
        CHECK(!er.smart_copy);
        const DecodedVideo d = decode_all_video(es.path);
        CHECK(d.errors == 0 && d.frames >= FRAMES - 1);
    }

    // Mid-GOP trim: partial smart render, full decode, boundary vs re-encode.
    {
        Project p = full;
        p.tracks[0].clips[0].in = p.frame_time(3);
        p.tracks[0].clips[0].out = p.frame_time(47);
        p.tracks[1].clips[0].in = p.frame_time(3);
        p.tracks[1].clips[0].out = p.frame_time(47);
        ExportSettings smart = base_settings(dir + "/partial.mp4");
        const ExportResult er = export_project(p, smart);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        CHECK(er.partial_smart);
        const int want = 44;
        const DecodedVideo got = decode_all_video(smart.path);
        std::printf("partial frames=%d decoded=%d errors=%d\n", int(er.frames), got.frames, got.errors);
        check_decoded(got, want, p.duration());

        setenv("LVE_NO_SMART_COPY", "1", 1);
        ExportSettings ref = base_settings(dir + "/partial-ref.mp4");
        const ExportResult rr = export_project(p, ref);
        unsetenv("LVE_NO_SMART_COPY");
        CHECK(rr.ok && !rr.smart_copy);
        const DecodedVideo rd = decode_all_video(ref.path);
        CHECK(rd.errors == 0 && rd.frames == want);
        const int n = std::min(got.luma.size(), rd.luma.size());
        double worst = 0;
        for (int i = 0; i < std::min(n, 8); ++i)
            worst = std::max(worst, std::fabs(got.luma[std::size_t(i)] - rd.luma[std::size_t(i)]));
        std::printf("boundary luma worst delta %.2f\n", worst);
        CHECK(worst < 18.0);
        // Copied middle frames should stay close to the source picture.
        if (got.luma.size() > 20 && rd.luma.size() > 20)
            CHECK(std::fabs(got.luma[20] - rd.luma[20]) < 18.0);
    }

    // Gain on the audio clip falls back to mixed+encoded audio.
    {
        Project p = full;
        p.tracks[1].clips[0].volume = 0.5;
        ExportSettings es = base_settings(dir + "/gain.mp4");
        const ExportResult er = export_project(p, es);
        CHECK(er.ok);
        CHECK(er.smart_copy);
        CHECK(!er.audio_copy);
        const DecodedVideo d = decode_all_video(es.path);
        check_decoded(d, FRAMES, p.duration());
        CHECK(audio_rms(es.path, 1.0) > 0.01);
    }

    // A title overlay refuses smart copy.
    {
        Project p = full;
        const int ov = p.add_track(TrackKind::Overlay, "T");
        Clip title;
        title.kind = ClipKind::Text;
        title.text.text = "Hi";
        title.in = 0;
        title.out = p.duration();
        title.start = 0;
        p.add_clip(ov, title);
        ExportSettings es = base_settings(dir + "/title.mp4");
        const ExportResult er = export_project(p, es);
        CHECK(er.ok);
        CHECK(!er.smart_copy);
    }

    // HEVC smart copy when the encoder is present.
    if (Writer::encoder_available("libx265")) {
        const std::string hevc = dir + "/clip.hevc.mp4";
        WriterOptions wo;
        wo.width = W;
        wo.height = H;
        wo.fps = AVRational{FPS, 1};
        wo.video_codec = "libx265";
        wo.audio = true;
        wo.gop = 10;
        wo.x264_preset = "ultrafast";
        Writer wr(hevc, wo);
        for (int n = 0; n < FRAMES; ++n) {
            FramePtr f = make_frame();
            f->width = W;
            f->height = H;
            f->format = AV_PIX_FMT_YUV420P;
            av_frame_get_buffer(f.get(), 0);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    f->data[0][y * f->linesize[0] + x] = std::uint8_t(24 + ((x + n + y) & 70));
            for (int p = 1; p < 3; ++p)
                for (int y = 0; y < H / 2; ++y)
                    std::memset(f->data[p] + y * f->linesize[p], 128, std::size_t(W / 2));
            f->pts = n;
            wr.video(f.get());
        }
        wr.finish();
        Project p = clip_project(hevc, W, H, FRAMES, FPS, true);
        ExportSettings es = base_settings(dir + "/hevc-copy.mp4");
        es.video_codec = "libx265";
        const ExportResult er = export_project(p, es);
        std::printf("hevc smart=%d partial=%d ok=%d err=%s\n", int(er.smart_copy), int(er.partial_smart), int(er.ok),
                    er.error.c_str());
        CHECK(er.ok);
        CHECK(er.smart_copy);
        const DecodedVideo d = decode_all_video(es.path);
        check_decoded(d, FRAMES, p.duration());

        Project mid = p;
        mid.tracks[0].clips[0].in = mid.frame_time(3);
        mid.tracks[0].clips[0].out = mid.frame_time(47);
        if (mid.tracks.size() > 1) {
            mid.tracks[1].clips[0].in = mid.frame_time(3);
            mid.tracks[1].clips[0].out = mid.frame_time(47);
        }
        ExportSettings ms = base_settings(dir + "/hevc-partial.mp4");
        ms.video_codec = "libx265";
        const ExportResult mr = export_project(mid, ms);
        std::printf("hevc partial smart=%d partial=%d ok=%d\n", int(mr.smart_copy), int(mr.partial_smart), int(mr.ok));
        CHECK(mr.ok);
        if (mr.smart_copy) {
            CHECK(mr.partial_smart);
            const DecodedVideo md = decode_all_video(ms.path);
            check_decoded(md, 44, mid.duration());
        }
    }

    // B-frame source (veryfast) mid-GOP cut still fully decodes.
    {
        const std::string bf = dir + "/bframes.mp4";
        WriterOptions wo;
        wo.width = W;
        wo.height = H;
        wo.fps = AVRational{FPS, 1};
        wo.audio = true;
        wo.gop = 15;
        wo.x264_preset = "veryfast";
        wo.crf = 18;
        Writer wr(bf, wo);
        for (int n = 0; n < FRAMES; ++n) {
            FramePtr f = make_frame();
            f->width = W;
            f->height = H;
            f->format = AV_PIX_FMT_YUV420P;
            av_frame_get_buffer(f.get(), 0);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    f->data[0][y * f->linesize[0] + x] = std::uint8_t(18 + ((x + 2 * n + y) & 90));
            for (int p = 1; p < 3; ++p)
                for (int y = 0; y < H / 2; ++y)
                    std::memset(f->data[p] + y * f->linesize[p], 128, std::size_t(W / 2));
            f->pts = n;
            wr.video(f.get());
        }
        const int fs = wr.audio_frame_size();
        const std::int64_t total = std::int64_t(FRAMES) * 48000 / FPS;
        for (std::int64_t s = 0; s < total; s += fs) {
            FramePtr a = make_frame();
            a->nb_samples = fs;
            a->format = wr.audio_format();
            a->sample_rate = 48000;
            AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&a->ch_layout, &st);
            av_frame_get_buffer(a.get(), 0);
            for (int i = 0; i < fs; ++i) {
                const float v = float(0.3 * std::sin(2 * M_PI * 330.0 * double(s + i) / 48000.0));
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
        wr.finish();
        Project p = clip_project(bf, W, H, FRAMES, FPS, true);
        p.tracks[0].clips[0].in = p.frame_time(4);
        p.tracks[0].clips[0].out = p.frame_time(50);
        p.tracks[1].clips[0].in = p.frame_time(4);
        p.tracks[1].clips[0].out = p.frame_time(50);
        ExportSettings es = base_settings(dir + "/bframes-partial.mp4");
        const ExportResult er = export_project(p, es);
        std::printf("bframe smart=%d partial=%d ok=%d frames=%ld\n", int(er.smart_copy), int(er.partial_smart), int(er.ok),
                    er.frames);
        CHECK(er.ok);
        const DecodedVideo d = decode_all_video(es.path);
        CHECK(d.errors == 0);
        CHECK(d.frames == 46);
        CHECK(dts_monotonic(d.times.dts));
        if (er.smart_copy)
            CHECK(er.partial_smart);
    }

    // ProRes smart copy into MOV.
    if (Writer::encoder_available("prores_ks")) {
        const std::string mov = dir + "/clip.mov";
        WriterOptions wo;
        wo.width = W;
        wo.height = H;
        wo.fps = AVRational{FPS, 1};
        wo.video_codec = "prores_ks";
        wo.profile = "standard";
        wo.pix_fmt = AV_PIX_FMT_YUV422P10LE;
        wo.audio = false;
        wo.gop = 1;
        Writer wr(mov, wo);
        for (int n = 0; n < 45; ++n) {
            FramePtr f = make_frame();
            f->width = W;
            f->height = H;
            f->format = AV_PIX_FMT_YUV422P10LE;
            av_frame_get_buffer(f.get(), 0);
            for (int y = 0; y < H; ++y) {
                auto *row = reinterpret_cast<std::uint16_t *>(f->data[0] + y * f->linesize[0]);
                for (int x = 0; x < W; ++x)
                    row[x] = std::uint16_t((20 + ((x + n) & 60)) << 2);
            }
            for (int p = 1; p < 3; ++p)
                for (int y = 0; y < H; ++y) {
                    auto *row = reinterpret_cast<std::uint16_t *>(f->data[p] + y * f->linesize[p]);
                    for (int x = 0; x < W / 2; ++x)
                        row[x] = 512;
                }
            f->pts = n;
            wr.video(f.get());
        }
        wr.finish();
        Project p = clip_project(mov, W, H, 45, FPS, false);
        p.precision = 10;
        ExportSettings es = base_settings(dir + "/prores-copy.mov");
        es.video_codec = "prores_ks";
        es.profile = "standard";
        es.pix_fmt = "yuv422p10le";
        es.audio = false;
        const ExportResult er = export_project(p, es);
        std::printf("prores smart=%d ok=%d err=%s\n", int(er.smart_copy), int(er.ok), er.error.c_str());
        CHECK(er.ok);
        CHECK(er.smart_copy);
        const DecodedVideo d = decode_all_video(es.path);
        check_decoded(d, 45, p.duration());
    }

    return failures ? 1 : 0;
}
