// SPDX-License-Identifier: GPL-3.0-or-later

#include "exporter.hpp"

#include "conform.hpp"

#include "audio_mixer.hpp"
#include "captions.hpp"
#include "compositor.hpp"
#include "export_queue.hpp"

#include <glib.h>

extern "C" {
#include <libavutil/imgutils.h>
}
#include <glib/gstdio.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <utility>

namespace lve {

const std::vector<ExportPreset> &export_presets() {
    static const std::vector<ExportPreset> list = {
        {"youtube-1080p", "YouTube 1080p", "H.264 + AAC \u00b7 MP4 \u00b7 1920\u00d71080", "mp4"},
        // Perf round 1 (item 15).
        {"hardware-1080p", "Fast (hardware) 1080p", "H.264 on the GPU (VA-API / NVENC, else x264) + AAC \u00b7 MP4", "mp4"},
        {"youtube-4k", "YouTube 4K", "H.264 + AAC \u00b7 MP4 \u00b7 3840\u00d72160", "mp4"},
        {"small-720p", "Small / Web 720p", "H.264 + AAC \u00b7 MP4 \u00b7 1280\u00d7720", "mp4"},
        {"open-av1", "Open formats", "AV1 + Opus \u00b7 WebM", "webm"},
        {"archive", "Archive (high quality)", "H.264 CRF 12 + FLAC \u00b7 MKV", "mkv"},
        {"audio-only", "Audio only", "Opus \u00b7 FLAC \u00b7 MP3", "opus"},
        // FW3: mastering and hand-off formats.
        {"prores-422", "ProRes 422", "10-bit 4:2:2 + 24-bit PCM \u00b7 MOV", "mov"},
        {"prores-422hq", "ProRes 422 HQ", "10-bit 4:2:2 + 24-bit PCM \u00b7 MOV", "mov"},
        {"prores-4444", "ProRes 4444", "10-bit 4:4:4 + 24-bit PCM \u00b7 MOV", "mov"},
        {"dnxhr-hq", "DNxHR HQ", "8-bit 4:2:2 + 24-bit PCM \u00b7 MOV", "mov"},
        {"dnxhr-hqx", "DNxHR HQX", "10-bit 4:2:2 + 24-bit PCM \u00b7 MOV", "mov"},
        {"hevc-10bit", "HEVC 10-bit", "H.265 Main 10 + AAC \u00b7 MP4", "mp4"},
        {"h264-422-10bit", "H.264 4:2:2 10-bit", "High 4:2:2 intra-ish + 24-bit PCM \u00b7 MOV", "mov"},
        {"ffv1", "FFV1 lossless", "FFV1 v3 10-bit 4:2:2 + FLAC \u00b7 MKV", "mkv"},
        {"png-sequence", "PNG sequence", "16-bit RGB frames + WAV", "png"},
        {"tiff-sequence", "TIFF sequence", "16-bit RGB frames + WAV", "tif"},
    };
    return list;
}

ExportSettings preset_settings(const std::string &id) {
    ExportSettings s;
    if (id == "youtube-4k") {
        s.width = 3840;
        s.height = 2160;
        s.crf = 20;
        s.audio_bitrate = 256000;
        s.loudnorm = true;
    } else if (id == "small-720p") {
        s.width = 1280;
        s.height = 720;
        s.crf = 24;
        s.audio_bitrate = 128000;
    } else if (id == "open-av1") {
        s.video_codec = Writer::encoder_available("libsvtav1") ? "libsvtav1" : "libaom-av1";
        s.audio_codec = "libopus";
        s.crf = 32;
        s.speed = "medium";
        s.audio_bitrate = 160000;
    } else if (id == "hardware-1080p") {
        // The GPU's encoder when one works here; x264 at its fastest else.
        const std::string hw = Writer::hardware_h264_encoder();
        s.video_codec = hw.empty() ? "libx264" : hw;
        s.speed = hw.empty() ? "superfast" : "veryfast";
        s.crf = hw.empty() ? 21 : 23;
    } else if (id == "archive") {
        s.crf = 12;
        s.speed = "fast";
        s.audio_codec = "flac";
    } else if (id.rfind("prores-", 0) == 0) {
        s.video_codec = "prores_ks";
        s.profile = id == "prores-422" ? "standard" : id == "prores-422hq" ? "hq" : "4444";
        s.pix_fmt = id == "prores-4444" ? "yuv444p10le" : "yuv422p10le";
        s.audio_codec = "pcm_s24le";
    } else if (id == "dnxhr-hq" || id == "dnxhr-hqx") {
        s.video_codec = "dnxhd";
        s.profile = id == "dnxhr-hq" ? "dnxhr_hq" : "dnxhr_hqx";
        s.pix_fmt = id == "dnxhr-hq" ? "yuv422p" : "yuv422p10le";
        s.audio_codec = "pcm_s24le";
    } else if (id == "hevc-10bit") {
        const std::string hw = Writer::hardware_hevc_encoder();
        s.video_codec = hw.empty() ? "libx265" : hw;
        s.pix_fmt = hw.find("vaapi") != std::string::npos ? "nv12" : "yuv420p10le";
        s.crf = 20;
        s.speed = "fast";
        s.audio_bitrate = 256000;
    } else if (id == "h264-422-10bit") {
        s.pix_fmt = "yuv422p10le";
        s.crf = 14;
        s.speed = "fast";
        s.audio_codec = "pcm_s24le";
    } else if (id == "ffv1") {
        s.video_codec = "ffv1";
        s.pix_fmt = "yuv422p10le";
        s.audio_codec = "flac";
    } else if (id == "png-sequence" || id == "tiff-sequence") {
        s.video_codec = id == "png-sequence" ? "png" : "tiff";
        s.pix_fmt = id == "png-sequence" ? "rgb48be" : "rgb48le";
        s.audio_codec = "pcm_s24le";
    } else if (id == "audio-only") {
        s.video = false;
        s.audio_codec = "libopus";
        s.audio_bitrate = 160000;
    } else {  // youtube-1080p
        s.width = 1920;
        s.height = 1080;
        s.crf = 20;
        s.audio_bitrate = 192000;
        s.loudnorm = true;
    }
    return s;
}

double estimate_bytes(const Project &p, const ExportSettings &s) {
    const Micros end = s.end < 0 ? p.duration() : s.end;
    const double secs = std::max<double>(0, double(end - s.start) / kSecond);
    double bps = 0;
    if (s.video) {
        const int w = s.width > 0 ? s.width : p.width;
        const int h = s.height > 0 ? s.height : int(double(w) * p.height / p.width);
        const double pixels = double(w) * h;
        double mbps = 8.0 * std::pow(pixels / (1920.0 * 1080.0), 0.75) * std::pow(2.0, (20.0 - s.crf) / 6.0);
        const double fps = s.fps_num > 0 ? double(s.fps_num) / s.fps_den : double(p.fps_num) / p.fps_den;
        const double hd30 = pixels / (1920.0 * 1080.0) * fps / 30.0;  // intra codecs scale with pixels/s
        if (s.video_codec == "prores_ks")
            mbps = (s.profile == "4444" ? 330 : s.profile == "hq" ? 220 : s.profile == "lt" ? 102 : s.profile == "proxy" ? 45 : 147) * hd30;
        else if (s.video_codec == "dnxhd")
            mbps = (s.profile == "dnxhr_hqx" || s.profile == "dnxhr_hq" ? 220 : s.profile == "dnxhr_444" ? 440 : 145) * hd30;
        else if (s.video_codec == "ffv1")
            mbps = 500 * hd30;
        else if (s.video_codec == "png" || s.video_codec == "tiff")
            mbps = (s.video_codec == "png" ? 1200 : 2400) * hd30;
        else if (s.video_codec != "libx264")
            mbps *= 0.55;
        else if (s.pix_fmt.find("422") != std::string::npos)
            mbps *= 1.6;
        bps += mbps * 1e6;
    }
    if (s.audio)
        bps += s.audio_codec == "flac"        ? 900000.0
               : s.audio_codec == "pcm_s24le" ? 2304000.0
               : s.audio_codec.rfind("pcm_", 0) == 0 ? 1536000.0
                                                     : s.audio_bitrate;
    return bps * secs / 8.0;
}

bool is_sequence_codec(const std::string &codec) { return codec == "png" || codec == "tiff"; }

std::string sequence_pattern(const std::string &path) {
    std::string b = path, ext;
    const auto slash = b.rfind('/');
    const auto dot = b.rfind('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        ext = b.substr(dot);
        b = b.substr(0, dot);
    }
    // A literal % in the name must not become a format directive.
    std::string esc;
    for (char ch : b) {
        esc += ch;
        if (ch == '%')
            esc += '%';
    }
    return esc + "_%06d" + ext;
}

AVPixelFormat export_pix_fmt(const ExportSettings &s) {
    if (!s.pix_fmt.empty())
        return av_get_pix_fmt(s.pix_fmt.c_str());
    return is_sequence_codec(s.video_codec) ? AV_PIX_FMT_RGB24 : AV_PIX_FMT_YUV420P;
}

void export_working_space(const Project &project, const ExportSettings &s, int &depth, int &chroma) {
    depth = project.precision > 8 ? 10 : 8;
    chroma = 420;
    const AVPixelFormat f = export_pix_fmt(s);
    if (const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f)) {
        if (d->comp[0].depth > 8)
            depth = 10;
        if (d->flags & AV_PIX_FMT_FLAG_RGB)
            chroma = 444;
        else if (d->log2_chroma_w == 0 && d->log2_chroma_h == 0)
            chroma = 444;
        else if (d->log2_chroma_h == 0)
            chroma = 422;
    }
}

namespace {

std::string temp_path_for(const std::string &path) {
    gchar *dir = g_path_get_dirname(path.c_str());
    gchar *base = g_path_get_basename(path.c_str());
    std::string b = base, ext;
    const auto dot = b.rfind('.');
    if (dot != std::string::npos) {
        ext = b.substr(dot);
        b = b.substr(0, dot);
    }
    std::string out = std::string(dir) + "/." + b + ".partial" + ext;
    g_free(dir);
    g_free(base);
    return out;
}

}  // namespace

// Perf round 1 (item 3): how many render workers an export uses. 1 is the
// old single loop. LVE_EXPORT_RENDER_THREADS overrides the settings.
int export_render_threads(const ExportSettings &s, std::int64_t frames) {
    int n = s.render_threads;
    if (const char *env = std::getenv("LVE_EXPORT_RENDER_THREADS"); env && std::atoi(env) > 0)
        n = std::atoi(env);
    if (n <= 0) {
        // Automatic: decided after timing a few frames (-1 asks for that).
        return frames < 16 ? 1 : -1;
    }
    if (frames < 16)
        n = 1;
    return std::clamp(n, 1, 8);
}

// Round 2: contiguous ranges, snapped to clip cuts when that still leaves
// every worker a useful stretch.
std::vector<std::pair<std::int64_t, std::int64_t>> export_ranges(const Project &project, Micros start, Micros end,
                                                                int fps_num, int fps_den, std::int64_t count,
                                                                int workers) {
    std::vector<std::pair<std::int64_t, std::int64_t>> ranges;
    workers = std::max(1, workers);
    std::vector<std::int64_t> cuts;
    cuts.push_back(0);
    for (const Track &tr : project.tracks) {
        for (const Clip &c : tr.clips) {
            if (c.end() <= start || c.start >= end)
                continue;
            const Micros rel = std::max<Micros>(0, c.start - start);
            const std::int64_t k = av_rescale(rel, fps_num, kSecond * std::int64_t(fps_den));
            if (k > 0 && k < count)
                cuts.push_back(k);
        }
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    for (int w = 0; w < workers; ++w) {
        std::int64_t from = count * w / workers;
        std::int64_t to = count * (w + 1) / workers;
        if (!cuts.empty() && w > 0) {
            auto it = std::lower_bound(cuts.begin(), cuts.end(), from);
            if (it != cuts.end() && *it - from < std::max<std::int64_t>(8, count / (workers * 8)))
                from = *it;
            else if (it != cuts.begin() && from - *std::prev(it) < std::max<std::int64_t>(8, count / (workers * 8)))
                from = *std::prev(it);
        }
        ranges.push_back({from, to});
    }
    ranges.front().first = 0;
    ranges.back().second = count;
    for (int w = 1; w < workers; ++w) {
        if (ranges[std::size_t(w)].first < ranges[std::size_t(w - 1)].second)
            ranges[std::size_t(w)].first = ranges[std::size_t(w - 1)].second;
        ranges[std::size_t(w - 1)].second = ranges[std::size_t(w)].first;
    }
    return ranges;
}

namespace {

bool keyframe_at(const std::string &path, Micros t) {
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
    Micros best = INT64_MIN;
    for (int n = 0; n < 400 && av_read_frame(fmt, pkt) >= 0; ++n) {
        if (pkt->stream_index == vs && pkt->pts != AV_NOPTS_VALUE) {
            Micros pt = av_rescale_q(pkt->pts, st->time_base, AVRational{1, 1000000});
            if (st->start_time != AV_NOPTS_VALUE)
                pt -= av_rescale_q(st->start_time, st->time_base, AVRational{1, 1000000});
            if (pt + 2000 >= t && (pkt->flags & AV_PKT_FLAG_KEY))
                key = std::llabs(pt - t) <= 40000;
            if (pt > t + 40000)
                break;
            best = pt;
        }
        av_packet_unref(pkt);
    }
    (void)best;
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
    return key;
}

bool clip_plain(const Project &p, const Clip &c) {
    if (c.kind != ClipKind::Media || c.path.empty() || is_sequence_path(c.path))
        return false;
    if (c.speed != 1.0 || c.hold > 0 || !c.fit || c.fill || !c.effects.empty() || !c.keys.empty())
        return false;
    if (c.transition > 0 || std::fabs(c.xf.rotation) > 0.01 || c.xf.opacity < 0.999 || c.xf.scale != 1.0)
        return false;
    if (!c.grade.identity())
        return false;
    if (c.interp.any())
        return false;
    (void)p;
    return true;
}

// Round 4: stream-copy H.264 when the timeline is straight cuts of matching
// sources and every cut lands on a keyframe. Audio is mixed and encoded.
bool try_smart_copy(const Project &project, const ExportSettings &s, Micros start, Micros end, int fps_num, int fps_den,
                    const std::string &tmp, ExportResult &r) {
    if (const char *off = std::getenv("LVE_NO_SMART_COPY"); off && *off == '1')
        return false;
    if (!s.video || s.video_codec != "libx264")
        return false;
    if (s.loudnorm || s.loudness_target != 0)
        return false;
    if (!s.lut.empty() || (s.lut_from_project && !project.output_lut.empty()))
        return false;
    if (project.precision > 8)
        return false;
    if (s.captions != CaptionExport::None && !caption_cues(project).empty())
        return false;
    if (s.chapters && !project.markers.empty())
        return false;
    // Soft subtitles and chapters are written by the normal Writer path.
    const std::string ext = s.path.size() > 4 ? s.path.substr(s.path.rfind('.') + 1) : "";
    if (ext != "mp4" && ext != "mov" && ext != "m4v")
        return false;
    if (s.width > 0 && s.width != project.width)
        return false;
    if (s.height > 0 && s.height != project.height)
        return false;
    if (s.fps_num > 0 && (s.fps_num != project.fps_num || s.fps_den != project.fps_den))
        return false;
    if (start != 0 || end != project.duration())
        return false;

    const Track *video = nullptr;
    for (const Track &tr : project.tracks) {
        if (tr.hidden)
            continue;
        if (tr.kind == TrackKind::Overlay && !tr.clips.empty())
            return false;
        if (tr.kind == TrackKind::Video) {
            if (video && !tr.clips.empty())
                return false;
            if (!tr.clips.empty())
                video = &tr;
        }
    }
    if (!video || video->clips.empty() || !video->lut.empty())
        return false;
    Micros expect = 0;
    for (const Clip &c : video->clips) {
        if (!clip_plain(project, c))
            return false;
        if (std::llabs(c.start - expect) > project.frame_time(1))
            return false;
        expect = c.end();
        if (!keyframe_at(c.path, c.in))
            return false;
    }

    AVFormatContext *out = nullptr;
    if (avformat_alloc_output_context2(&out, nullptr, nullptr, tmp.c_str()) < 0 || !out)
        return false;
    AVStream *vst = avformat_new_stream(out, nullptr);
    const AVCodec *aenc = s.audio ? avcodec_find_encoder_by_name(s.audio_codec.c_str()) : nullptr;
    AVCodecContext *actx = nullptr;
    AVStream *ast = nullptr;
    if (s.audio) {
        if (!aenc) {
            avformat_free_context(out);
            return false;
        }
        actx = avcodec_alloc_context3(aenc);
        actx->sample_rate = 48000;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&actx->ch_layout, &stereo);
        actx->sample_fmt = aenc->sample_fmts ? aenc->sample_fmts[0] : AV_SAMPLE_FMT_FLTP;
        actx->bit_rate = s.audio_bitrate;
        actx->time_base = AVRational{1, 48000};
        if (out->oformat->flags & AVFMT_GLOBALHEADER)
            actx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(actx, aenc, nullptr) < 0) {
            avcodec_free_context(&actx);
            avformat_free_context(out);
            return false;
        }
        ast = avformat_new_stream(out, nullptr);
        avcodec_parameters_from_context(ast->codecpar, actx);
        ast->time_base = actx->time_base;
    }

    bool header_ok = false;
    AVPacket *pkt = av_packet_alloc();
    std::int64_t frames = 0;
    try {
        Micros timeline = 0;
        for (const Clip &c : video->clips) {
            AVFormatContext *in = nullptr;
            check(avformat_open_input(&in, c.path.c_str(), nullptr, nullptr), "smart copy open");
            check(avformat_find_stream_info(in, nullptr), "smart copy probe");
            const int vs = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            if (vs < 0)
                throw AvError("smart copy: no video");
            AVStream *ist = in->streams[vs];
            if (ist->codecpar->codec_id != AV_CODEC_ID_H264 || ist->codecpar->width != project.width ||
                ist->codecpar->height != project.height) {
                avformat_close_input(&in);
                throw AvError("smart copy: source does not match");
            }
            if (!header_ok) {
                avcodec_parameters_copy(vst->codecpar, ist->codecpar);
                vst->codecpar->codec_tag = 0;
                vst->time_base = ist->time_base;
                vst->avg_frame_rate = AVRational{fps_num, fps_den};
                if (!(out->oformat->flags & AVFMT_NOFILE))
                    check(avio_open(&out->pb, tmp.c_str(), AVIO_FLAG_WRITE), "smart copy create");
                AVDictionary *opts = nullptr;
                av_dict_set(&opts, "movflags", "+faststart", 0);
                check(avformat_write_header(out, &opts), "smart copy header");
                av_dict_free(&opts);
                header_ok = true;
            }
            std::int64_t seek = av_rescale_q(c.in, AVRational{1, 1000000}, ist->time_base);
            if (ist->start_time != AV_NOPTS_VALUE)
                seek += ist->start_time;
            av_seek_frame(in, vs, seek, AVSEEK_FLAG_BACKWARD);
            bool first = true;
            while (av_read_frame(in, pkt) >= 0) {
                if (pkt->stream_index != vs) {
                    av_packet_unref(pkt);
                    continue;
                }
                Micros pt = 0;
                if (pkt->pts != AV_NOPTS_VALUE) {
                    pt = av_rescale_q(pkt->pts, ist->time_base, AVRational{1, 1000000});
                    if (ist->start_time != AV_NOPTS_VALUE)
                        pt -= av_rescale_q(ist->start_time, ist->time_base, AVRational{1, 1000000});
                }
                if (pt + 1000 < c.in) {
                    av_packet_unref(pkt);
                    continue;
                }
                if (pt >= c.out - 1000) {
                    av_packet_unref(pkt);
                    break;
                }
                if (first && !(pkt->flags & AV_PKT_FLAG_KEY)) {
                    av_packet_unref(pkt);
                    avformat_close_input(&in);
                    throw AvError("smart copy: cut is not a keyframe");
                }
                first = false;
                const Micros rel = timeline + (pt - c.in);
                pkt->pts = av_rescale_q(rel, AVRational{1, 1000000}, vst->time_base);
                pkt->dts = pkt->dts == AV_NOPTS_VALUE
                               ? pkt->pts
                               : av_rescale_q(timeline + (av_rescale_q(pkt->dts, ist->time_base, AVRational{1, 1000000}) -
                                                          (ist->start_time != AV_NOPTS_VALUE
                                                               ? av_rescale_q(ist->start_time, ist->time_base,
                                                                              AVRational{1, 1000000})
                                                               : 0) -
                                                          c.in),
                                              AVRational{1, 1000000}, vst->time_base);
                pkt->duration = av_rescale_q(pkt->duration, ist->time_base, vst->time_base);
                pkt->stream_index = vst->index;
                pkt->pos = -1;
                check(av_interleaved_write_frame(out, pkt), "smart copy write");
                av_packet_unref(pkt);
                ++frames;
            }
            avformat_close_input(&in);
            timeline += c.duration();
        }
        if (actx && ast) {
            AudioMixer mix(project, actx->sample_fmt, actx->frame_size > 0 ? actx->frame_size : 1024);
            mix.seek(0);
            const std::int64_t total = av_rescale(project.duration(), 48000, kSecond);
            std::int64_t done = 0;
            AVPacket *ap = av_packet_alloc();
            while (done < total) {
                FramePtr a = mix.next();
                a->pts = done;
                done += a->nb_samples;
                check(avcodec_send_frame(actx, a.get()), "smart copy audio");
                for (;;) {
                    const int ret = avcodec_receive_packet(actx, ap);
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                        break;
                    check(ret, "smart copy audio packet");
                    av_packet_rescale_ts(ap, actx->time_base, ast->time_base);
                    ap->stream_index = ast->index;
                    check(av_interleaved_write_frame(out, ap), "smart copy audio write");
                    av_packet_unref(ap);
                }
            }
            avcodec_send_frame(actx, nullptr);
            for (;;) {
                const int ret = avcodec_receive_packet(actx, ap);
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                    break;
                check(ret, "smart copy audio flush");
                av_packet_rescale_ts(ap, actx->time_base, ast->time_base);
                ap->stream_index = ast->index;
                check(av_interleaved_write_frame(out, ap), "smart copy audio write");
                av_packet_unref(ap);
            }
            av_packet_free(&ap);
        }
        av_write_trailer(out);
    } catch (...) {
        av_packet_free(&pkt);
        avcodec_free_context(&actx);
        if (out->pb)
            avio_closep(&out->pb);
        avformat_free_context(out);
        g_unlink(tmp.c_str());
        return false;
    }
    av_packet_free(&pkt);
    avcodec_free_context(&actx);
    if (out->pb)
        avio_closep(&out->pb);
    avformat_free_context(out);
    r.frames = long(frames);
    r.smart_copy = true;
    r.video_codec = "copy-h264";
    r.width = project.width;
    r.height = project.height;
    r.seconds_of_video = double(project.duration()) / kSecond;
    return frames > 0;
}

}  // namespace

ExportResult export_project(const Project &project, const ExportSettings &s) {
    const auto t0 = std::chrono::steady_clock::now();
    ExportResult r;
    const bool seq = s.video && is_sequence_codec(s.video_codec);
    // Everything is written aside first (a hidden file, or for a sequence a
    // hidden folder and a hidden .wav) and moved into place at the end.
    std::string tmp, seq_dir, seq_final_dir, wav_final, wav_tmp;
    if (seq) {
        gchar *d = g_path_get_dirname(s.path.c_str());
        gchar *b = g_path_get_basename(s.path.c_str());
        seq_final_dir = d;
        std::string base = b;
        g_free(d);
        g_free(b);
        if (auto dot = base.rfind('.'); dot != std::string::npos)
            base = base.substr(0, dot);
        seq_dir = seq_final_dir + "/." + base + ".partial-frames";
        gchar *pb = g_path_get_basename(s.path.c_str());
        // The whole path is a pattern: a % in a folder name is escaped too.
        tmp = sequence_pattern(seq_dir + "/" + pb);
        g_free(pb);
        if (s.audio) {
            wav_final = seq_final_dir + "/" + base + ".wav";
            wav_tmp = temp_path_for(wav_final);
        }
    } else {
        tmp = temp_path_for(s.path);
    }
    auto discard = [&] {
        if (seq) {
            if (GDir *dd = g_dir_open(seq_dir.c_str(), 0, nullptr)) {
                while (const char *n = g_dir_read_name(dd))
                    g_unlink((seq_dir + "/" + n).c_str());
                g_dir_close(dd);
            }
            g_rmdir(seq_dir.c_str());
            if (!wav_tmp.empty())
                g_unlink(wav_tmp.c_str());
        } else {
            g_unlink(tmp.c_str());
        }
    };
    std::thread loud_thread;
    std::atomic<bool> loud_cancel{false};
    auto join_loudness = [&] {
        loud_cancel = true;
        if (loud_thread.joinable())
            loud_thread.join();
    };
    try {
        if (s.path.empty())
            throw AvError("no file name");
        if (!s.video && !s.audio)
            throw AvError("nothing to export");
        const int fps_num = s.fps_num > 0 ? s.fps_num : project.fps_num;
        const int fps_den = s.fps_num > 0 ? s.fps_den : project.fps_den;
        const Micros end = s.end < 0 ? project.duration() : std::min(s.end, project.duration());
        const Micros start = std::clamp<Micros>(s.start, 0, std::max<Micros>(0, end));
        if (end - start <= 0)
            throw AvError("the timeline is empty");

        if (try_smart_copy(project, s, start, end, fps_num, fps_den, tmp, r)) {
            if (g_rename(tmp.c_str(), s.path.c_str()) != 0)
                throw AvError("cannot write " + s.path);
            r.ok = true;
            r.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            r.realtime_factor = r.wall_seconds > 0 ? r.seconds_of_video / r.wall_seconds : 0;
            return r;
        }

        const Project picture = project_for_caption_export(project, s.captions);

        std::unique_ptr<Compositor> comp;
        CompositorOptions co;
        if (s.video) {
            co.scale = s.width > 0 ? double(s.width) / picture.width : 1.0;
            co.out_format = export_pix_fmt(s);
            if (Writer::is_hardware_codec(s.video_codec) && s.video_codec.find("_vaapi") != std::string::npos &&
                co.out_format == AV_PIX_FMT_YUV420P)
                co.out_format = AV_PIX_FMT_NV12;
            if (co.out_format == AV_PIX_FMT_NONE)
                throw AvError("unknown pixel format " + s.pix_fmt);
            export_working_space(picture, s, co.depth, co.chroma);
            co.output_lut = !s.lut.empty() ? s.lut : s.lut_from_project ? picture.output_lut : std::string();
            co.keep_window = kSecond / 2;  // export only goes forward
            co.frame_cache_mb = 0;
            comp = std::make_unique<Compositor>(picture, co);
            r.width = comp->width();
            r.height = comp->height();
        }
        WriterOptions wo;
        wo.width = r.width ? r.width : project.width;
        wo.height = r.height ? r.height : project.height;
        wo.fps = AVRational{fps_num, fps_den};
        wo.video = s.video;
        wo.audio = s.audio && !seq;
        wo.video_codec = s.video_codec;
        wo.audio_codec = s.audio_codec;
        wo.profile = s.profile;
        if (s.video) {
            wo.pix_fmt = export_pix_fmt(s);
            if (Writer::is_hardware_codec(s.video_codec) && s.video_codec.find("_vaapi") != std::string::npos &&
                wo.pix_fmt == AV_PIX_FMT_YUV420P)
                wo.pix_fmt = AV_PIX_FMT_NV12;
        }
        if (seq)
            // RGB frames: full-range BT.709 (sRGB-ish) pictures.
            wo.colour = ColourTags{AVCOL_SPC_RGB, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_IEC61966_2_1};
        wo.x264_preset = s.speed;
        wo.crf = s.crf;
        wo.gop = std::max(1, int(std::lround(2.0 * fps_num / fps_den)));
        wo.audio_bitrate = s.audio_bitrate;
        if (s.video && (s.captions == CaptionExport::Soft || s.captions == CaptionExport::Both) && !seq) {
            auto cues = caption_cues(project);
            const Track *ct = project.track(caption_track(project));
            // Soft subtitles are a separate stream the player can toggle, so a
            // hidden captions track still writes them. Burn-in stays off while
            // the track is hidden (project_for_caption_export / compositor).
            if (ct && !cues.empty()) {
                std::vector<Cue> clipped;
                for (Cue c : cues) {
                    if (c.end <= start || c.start >= end)
                        continue;
                    c.start = std::max(c.start, start) - start;
                    c.end = std::min(c.end, end) - start;
                    if (c.end > c.start)
                        clipped.push_back(c);
                }
                if (!clipped.empty()) {
                    wo.subtitle_codec = subtitle_codec_for_path(s.path);
                    wo.subtitles = std::move(clipped);
                }
            }
        }
        if (s.video && s.chapters && !seq && !project.markers.empty()) {
            const std::string ext = s.path.size() > 4 ? s.path.substr(s.path.rfind('.') + 1) : "";
            std::string low = ext;
            for (char &c : low)
                c = char(std::tolower(static_cast<unsigned char>(c)));
            if (low == "mp4" || low == "mov" || low == "m4v" || low == "mkv") {
                wo.chapters = project.markers;
                wo.chapter_origin = start;
                wo.chapter_end = end;
            }
        }
        discard();
        if (seq && g_mkdir_with_parents(seq_dir.c_str(), 0755) != 0)
            throw AvError("cannot write " + seq_dir);
        std::unique_ptr<Writer> writer;
        try {
            writer = std::make_unique<Writer>(tmp, wo);
        } catch (const std::exception &err) {
            if (!Writer::is_hardware_codec(wo.video_codec))
                throw;
            // Item 15: the GPU encoder would not open: software instead.
            const bool hevc = wo.video_codec.find("hevc") != std::string::npos;
            std::fprintf(stderr, "lunduke-video-editor: %s did not open (%s); using %s\n", wo.video_codec.c_str(),
                         err.what(), hevc ? "libx265" : "libx264");
            wo.video_codec = hevc ? "libx265" : "libx264";
            wo.x264_preset = hevc ? "fast" : "superfast";
            if (hevc)
                wo.pix_fmt = AV_PIX_FMT_YUV420P10LE;
            discard();
            writer = std::make_unique<Writer>(tmp, wo);
        }
        r.video_codec = wo.video ? wo.video_codec : std::string();
        // A sequence's sound goes to its own WAV.
        std::unique_ptr<Writer> wav;
        if (seq && s.audio) {
            WriterOptions ao;
            ao.video = false;
            ao.audio = true;
            ao.audio_codec = s.audio_codec.rfind("pcm_", 0) == 0 ? s.audio_codec : "pcm_s24le";
            wav = std::make_unique<Writer>(wav_tmp, ao);
        }
        Writer *audio_out = wav ? wav.get() : writer.get();

        // FW11: clips set to optical flow need their render; make any that
        // are missing first (the preview blends until then; export does not).
        if (s.video) {
            std::atomic<bool> stop{false};
            for (const Track &t : project.tracks) {
                if (!t.picture() || t.hidden)
                    continue;
                for (const Clip &c : t.clips) {
                    if (c.kind != ClipKind::Media || c.interp.motion != 2 || c.end() <= start || c.start >= end)
                        continue;
                    int order = 0;
                    double fps = 0;
                    try {
                        VideoSource probe(c.path);
                        order = probe.field_order();
                        const AVRational fr = probe.frame_rate();
                        fps = fr.num > 0 ? av_q2d(fr) : 0;
                    } catch (const std::exception &) {
                        continue;  // offline: left out like any missing file
                    }
                    const ConformPlan plan = conform_plan(c, order, fps, project.fps());
                    if (plan.cache.empty() || g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS))
                        continue;
                    std::string err;
                    const bool ok = render_conform_cache(c.path, plan, [&](double) {
                        if (s.progress && !s.progress(0))
                            stop = true;
                    }, &stop, &err);
                    if (stop) {
                        r.cancelled = true;
                        throw AvError("cancelled");
                    }
                    if (!ok)
                        std::fprintf(stderr, "lunduke-video-editor: optical flow for %s: %s (blending instead)\n",
                                     c.path.c_str(), err.c_str());
                }
            }
        }

        // Loudness (PW4): measure the mix first, then a fixed gain (and a
        // limiter if the peaks need it). The written sound is measured too.
        const double target = s.loudness_target != 0 ? s.loudness_target : s.loudnorm ? -14.0 : 0.0;
        const double share = s.audio && target != 0 ? 0.15 : 0.0;  // of the progress bar
        std::string post;
        Loudness loud_measured;
        auto finish_loudness = [&] {
            if (share <= 0)
                return;
            if (loud_thread.joinable())
                loud_thread.join();
            r.loudness_before = loud_measured;
            if (!r.loudness_before.valid) {
                if (s.progress && !s.progress(0)) {
                    r.cancelled = true;
                    throw AvError("cancelled");
                }
            } else {
                post = loudness_filter(r.loudness_before, target, s.true_peak);
                double extra = 0;
                for (int pass = 0; pass < 2 && post.find("alimiter") != std::string::npos; ++pass) {
                    const Loudness got = measure_project(
                        project, start, end, [&](double) { return !s.progress || s.progress(share); }, post);
                    if (!got.valid || std::fabs(got.integrated - target) < 0.3)
                        break;
                    extra += target - got.integrated;
                    post = loudness_filter(r.loudness_before, target, s.true_peak, extra);
                }
            }
        };
        struct LoudJoin {
            std::thread &th;
            std::atomic<bool> &cancel;
            ~LoudJoin() {
                cancel = true;
                if (th.joinable())
                    th.join();
            }
        } loud_join{loud_thread, loud_cancel};
        if (share > 0 && s.video) {
            // Round 2: measure loudness beside the video render instead of
            // a full audio pass first.
            loud_thread = std::thread([&] {
                loud_measured = measure_project(project, start, end, [&](double) { return !loud_cancel.load(); });
            });
        } else if (share > 0) {
            loud_measured = measure_project(project, start, end, [&](double f) {
                return !s.progress || s.progress(f * share);
            });
            finish_loudness();
        }
        auto progress = [&](double f) { return !s.progress || s.progress(share + f * (1.0 - share)); };
        LoudnessMeter out_meter(AudioMixer::kRate);

        std::unique_ptr<AudioMixer> mixer;
        auto ensure_mixer = [&] {
            if (!s.audio || mixer)
                return;
            mixer = std::make_unique<AudioMixer>(project, audio_out->audio_format(), audio_out->audio_frame_size(), post);
            mixer->seek(start);
        };
        if (share <= 0)
            ensure_mixer();

        const std::int64_t total_samples = av_rescale(end - start, AudioMixer::kRate, kSecond);
        std::int64_t audio_samples = 0;
        auto feed_audio = [&](std::int64_t need) {
            while (mixer && audio_samples < need && audio_samples < total_samples) {
                FramePtr a = mixer->next();
                a->pts = audio_samples;
                audio_samples += a->nb_samples;
                out_meter.feed(a.get());
                audio_out->audio(a.get());
            }
        };

        if (s.video) {
            const std::int64_t first = av_rescale(start, fps_num, kSecond * std::int64_t(fps_den));
            const std::int64_t last = av_rescale(end, fps_num, kSecond * std::int64_t(fps_den));
            const std::int64_t count = std::max<std::int64_t>(1, last - first);
            auto time_of = [&](std::int64_t k) { return start + av_rescale(k, kSecond * fps_den, fps_num); };
            int workers = export_render_threads(s, count);
            const bool automatic = workers < 0;
            if (automatic) {
                // The encoder and the filters already use every core; a
                // second compositor only pays when each frame takes long to
                // render (heavy effects). Time frames 3..8 (the first ones
                // open the files and build the graphs).
                const std::int64_t probe = std::min<std::int64_t>(count, 9);
                auto t0 = std::chrono::steady_clock::now();
                for (std::int64_t k = 0; k < probe; ++k) {
                    if (k == 3)
                        t0 = std::chrono::steady_clock::now();
                    comp->render(time_of(k));
                }
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() /
                    double(std::max<std::int64_t>(1, probe - 3));
                const unsigned hc = std::max(1u, std::thread::hardware_concurrency());
                if (ms >= 20.0 && hc >= 8)
                    workers = int(std::min(8u, std::max(2u, hc / 2)));
                else if (ms >= 12.0 && hc >= 4)
                    workers = 2;
                else
                    workers = 1;
                if (std::getenv("LVE_EXPORT_DEBUG"))
                    std::fprintf(stderr, "export: %.1f ms a frame, %d render worker(s)\n", ms, workers);
            }
            if (workers <= 1 && !automatic) {
                // Round 3: composite frame N+1 while the encoder writes N.
                std::mutex mu;
                std::condition_variable cv;
                std::deque<FramePtr> ready;
                bool done = false, stop = false;
                std::exception_ptr failure;
                std::thread render([&] {
                    try {
                        for (std::int64_t k = 0; k < count; ++k) {
                            {
                                std::unique_lock<std::mutex> lock(mu);
                                cv.wait(lock, [&] { return stop || ready.size() < 3; });
                                if (stop)
                                    return;
                            }
                            FramePtr f = comp->render(time_of(k));
                            f->pts = k;
                            std::lock_guard<std::mutex> lock(mu);
                            ready.push_back(std::move(f));
                            cv.notify_all();
                        }
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(mu);
                        failure = std::current_exception();
                    }
                    std::lock_guard<std::mutex> lock(mu);
                    done = true;
                    cv.notify_all();
                });
                try {
                    for (std::int64_t k = 0; k < count; ++k) {
                        FramePtr f;
                        {
                            std::unique_lock<std::mutex> lock(mu);
                            cv.wait(lock, [&] { return failure || !ready.empty() || done; });
                            if (failure)
                                break;
                            if (ready.empty())
                                break;
                            f = std::move(ready.front());
                            ready.pop_front();
                        }
                        cv.notify_all();
                        writer->video(f.get());
                        ++r.frames;
                        feed_audio(av_rescale(k + 1, std::int64_t(AudioMixer::kRate) * fps_den, fps_num));
                        if (!progress(double(k + 1) / count)) {
                            r.cancelled = true;
                            std::lock_guard<std::mutex> lock(mu);
                            stop = true;
                            cv.notify_all();
                            break;
                        }
                    }
                } catch (...) {
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        stop = true;
                    }
                    cv.notify_all();
                    render.join();
                    throw;
                }
                {
                    std::lock_guard<std::mutex> lock(mu);
                    stop = true;
                }
                cv.notify_all();
                render.join();
                if (failure)
                    std::rethrow_exception(failure);
                r.graphs_built = comp->graphs_built();
            } else {
                // Round 2: each worker owns one contiguous range (snapped to
                // cuts when that helps), so long-GOP footage is not re-seeked
                // at every interleaved chunk. Frames still leave in order.
                const int fb = std::max(1, av_image_get_buffer_size(co.out_format, comp->width(), comp->height(), 1));
                const std::int64_t budget = std::int64_t(192) << 20;
                const std::int64_t window = std::max<std::int64_t>(8, budget / std::max(1, fb));
                std::vector<std::unique_ptr<Compositor>> comps;
                comps.push_back(std::move(comp));
                for (int w = 1; w < workers; ++w)
                    comps.push_back(std::make_unique<Compositor>(picture, co));
                std::mutex mu;
                std::condition_variable cv;
                std::map<std::int64_t, FramePtr> ready;
                bool stop = false;
                std::exception_ptr failure;
                std::atomic<std::int64_t> next_out{0};
                // Round 3: more segments than workers so a worker that
                // finishes a plain stretch can take leftover work. Each
                // worker keeps one compositor and walks a segment forward.
                const int segs = std::max(workers, std::min(workers * 2, int(std::max<std::int64_t>(1, count / 16))));
                const auto steal = export_ranges(project, start, end, fps_num, fps_den, count, segs);
                std::atomic<int> next_seg{0};
                std::vector<std::thread> pool;
                for (int w = 0; w < workers; ++w) {
                    pool.emplace_back([&, w] {
                        Compositor &c = *comps[std::size_t(w)];
                        try {
                            for (;;) {
                                const int s = next_seg.fetch_add(1);
                                if (s >= segs)
                                    return;
                                const auto range = steal[std::size_t(s)];
                                for (std::int64_t k = range.first; k < range.second; ++k) {
                                    {
                                        std::unique_lock<std::mutex> lock(mu);
                                        // Do not let a later segment fill the
                                        // ready map while the encoder still
                                        // needs an earlier frame (master
                                        // deadlocked that way with 2 workers).
                                        cv.wait(lock, [&] {
                                            return stop || (k < next_out.load() + window &&
                                                            std::int64_t(ready.size()) < window);
                                        });
                                        if (stop)
                                            return;
                                    }
                                    FramePtr f = c.render(time_of(k));
                                    f->pts = k;
                                    std::lock_guard<std::mutex> lock(mu);
                                    ready[k] = std::move(f);
                                    cv.notify_all();
                                }
                            }
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(mu);
                            if (!failure)
                                failure = std::current_exception();
                            stop = true;
                            cv.notify_all();
                        }
                    });
                }
                auto halt = [&] {
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        stop = true;
                    }
                    cv.notify_all();
                    for (auto &th : pool)
                        th.join();
                    pool.clear();
                };
                try {
                    for (std::int64_t k = 0; k < count; ++k) {
                        FramePtr f;
                        {
                            std::unique_lock<std::mutex> lock(mu);
                            cv.wait(lock, [&] { return failure || ready.count(k); });
                            if (failure)
                                break;
                            f = std::move(ready[k]);
                            ready.erase(k);
                            next_out = k + 1;
                        }
                        cv.notify_all();
                        writer->video(f.get());
                        f.reset();
                        ++r.frames;
                        feed_audio(av_rescale(k + 1, std::int64_t(AudioMixer::kRate) * fps_den, fps_num));
                        if (!progress(double(k + 1) / count)) {
                            r.cancelled = true;
                            break;
                        }
                    }
                } catch (...) {
                    halt();
                    throw;
                }
                halt();
                if (failure)
                    std::rethrow_exception(failure);
                for (const auto &c : comps)
                    r.graphs_built += c->graphs_built();
            }
            r.seconds_of_video = double(r.frames) * fps_den / fps_num;
            if (share > 0) {
                finish_loudness();
                ensure_mixer();
            }
            if (!r.cancelled)
                feed_audio(total_samples);
        } else {
            ensure_mixer();
            while (audio_samples < total_samples) {
                feed_audio(audio_samples + AudioMixer::kRate / 10);
                if (!progress(double(audio_samples) / total_samples)) {
                    r.cancelled = true;
                    break;
                }
            }
            r.seconds_of_video = double(audio_samples) / AudioMixer::kRate;
        }
        if (r.cancelled) {
            join_loudness();
            writer.reset();
            wav.reset();
            discard();
        } else {
            writer->finish();
            writer.reset();
            if (wav) {
                wav->finish();
                wav.reset();
            }
            if (s.audio)
                r.loudness_after = out_meter.result();
            if (seq) {
                GDir *dd = g_dir_open(seq_dir.c_str(), 0, nullptr);
                if (!dd)
                    throw AvError("cannot write " + seq_final_dir);
                while (const char *n = g_dir_read_name(dd))
                    if (g_rename((seq_dir + "/" + n).c_str(), (seq_final_dir + "/" + n).c_str()) != 0) {
                        g_dir_close(dd);
                        throw AvError("cannot write " + seq_final_dir + "/" + n);
                    }
                g_dir_close(dd);
                g_rmdir(seq_dir.c_str());
                if (!wav_tmp.empty() && g_rename(wav_tmp.c_str(), wav_final.c_str()) != 0)
                    throw AvError("cannot write " + wav_final);
            } else if (g_rename(tmp.c_str(), s.path.c_str()) != 0) {
                throw AvError("cannot write " + s.path);
            }
            r.ok = true;
        }
    } catch (const std::exception &e) {
        join_loudness();
        if (!r.cancelled)
            r.error = e.what();
        discard();
    }
    join_loudness();
    r.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    r.realtime_factor = r.wall_seconds > 0 ? r.seconds_of_video / r.wall_seconds : 0;
    return r;
}

ExportResult export_project(const Project &project, const ExportOptions &o) {
    ExportSettings s;
    s.path = o.path;
    s.speed = o.x264_preset;
    s.crf = o.crf;
    s.audio_bitrate = o.audio_bitrate;
    s.start = o.start;
    s.end = o.end;
    s.progress = o.progress;
    return export_project(project, s);
}

}  // namespace lve
