// SPDX-License-Identifier: GPL-3.0-or-later

#include "exporter.hpp"

#include "conform.hpp"

#include "audio_mixer.hpp"
#include "captions.hpp"
#include "compositor.hpp"
#include "effects.hpp"
#include "grade.hpp"
#include "stabilize.hpp"
#include "export_queue.hpp"
#include "media.hpp"

#include <glib.h>

extern "C" {
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}
#include <glib/gstdio.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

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
    std::string esc_ext;
    for (char ch : ext) {
        esc_ext += ch;
        if (ch == '%')
            esc_ext += '%';
    }
    return esc + "_%06d" + esc_ext;
}

std::string sequence_frame_file(const std::string &path, int n) {
    std::string b = path, ext;
    const auto slash = b.rfind('/');
    const auto dot = b.rfind('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        ext = b.substr(dot);
        b = b.substr(0, dot);
    }
    char num[16];
    std::snprintf(num, sizeof num, "_%06d", n);
    return b + num + ext;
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

struct SourceProbe {
    std::string key;
    AVCodecParameters *video = nullptr;
    AVCodecParameters *audio = nullptr;
    AVRational video_tb{1, 30};
    AVRational audio_tb{1, 48000};
    AVRational fps{30, 1};
    Micros duration = 0;
    int rotation = 0;
    std::vector<Micros> keys;
    std::vector<Micros> video_pts;
    ~SourceProbe() {
        avcodec_parameters_free(&video);
        avcodec_parameters_free(&audio);
    }
    SourceProbe() = default;
    SourceProbe(const SourceProbe &) = delete;
    SourceProbe &operator=(const SourceProbe &) = delete;
};

std::mutex probe_mu;
std::map<std::string, std::unique_ptr<SourceProbe>> probe_cache;

std::string probe_key_for(const std::string &path) {
    struct stat st {};
    if (path.empty() || stat(path.c_str(), &st) != 0)
        return {};
    return path + "|" + std::to_string(std::int64_t(st.st_size)) + "|" + std::to_string(std::int64_t(st.st_mtime));
}

Micros packet_pts_us(const AVPacket *pkt, const AVStream *st) {
    const std::int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    if (ts == AV_NOPTS_VALUE)
        return INT64_MIN;
    Micros pt = av_rescale_q(ts, st->time_base, AVRational{1, 1000000});
    if (st->start_time != AV_NOPTS_VALUE)
        pt -= av_rescale_q(st->start_time, st->time_base, AVRational{1, 1000000});
    return pt;
}

const SourceProbe *probe_source(const std::string &path) {
    const std::string key = probe_key_for(path);
    if (key.empty())
        return nullptr;
    std::lock_guard<std::mutex> lock(probe_mu);
    auto it = probe_cache.find(key);
    if (it != probe_cache.end())
        return it->second.get();
    auto probe = std::make_unique<SourceProbe>();
    probe->key = key;
    AVFormatContext *fmt = nullptr;
    if (open_media_input(&fmt, path) < 0)
        return nullptr;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return nullptr;
    }
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs >= 0) {
        AVStream *st = fmt->streams[vs];
        probe->video = avcodec_parameters_alloc();
        avcodec_parameters_copy(probe->video, st->codecpar);
        probe->video_tb = st->time_base;
        probe->fps = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
        if (st->duration > 0)
            probe->duration = av_rescale_q(st->duration, st->time_base, AVRational{1, 1000000});
        if (st->codecpar->coded_side_data) {
            const AVPacketSideData *sd =
                av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data,
                                        AV_PKT_DATA_DISPLAYMATRIX);
            if (sd && sd->size >= 9 * int(sizeof(int32_t))) {
                const double rot = av_display_rotation_get(reinterpret_cast<const int32_t *>(sd->data));
                probe->rotation = int(std::lround(-rot)) % 360;
                if (probe->rotation < 0)
                    probe->rotation += 360;
            }
        }
        AVPacket *pkt = av_packet_alloc();
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vs) {
                const Micros pt = packet_pts_us(pkt, st);
                if (pt != INT64_MIN) {
                    probe->video_pts.push_back(pt);
                    if (pkt->flags & AV_PKT_FLAG_KEY)
                        probe->keys.push_back(pt);
                }
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        std::sort(probe->keys.begin(), probe->keys.end());
        probe->keys.erase(std::unique(probe->keys.begin(), probe->keys.end()), probe->keys.end());
        std::sort(probe->video_pts.begin(), probe->video_pts.end());
        probe->video_pts.erase(std::unique(probe->video_pts.begin(), probe->video_pts.end()), probe->video_pts.end());
        if (probe->duration <= 0 && !probe->video_pts.empty())
            probe->duration = probe->video_pts.back() + 40000;
    }
    const int as = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (as >= 0) {
        probe->audio = avcodec_parameters_alloc();
        avcodec_parameters_copy(probe->audio, fmt->streams[as]->codecpar);
        probe->audio_tb = fmt->streams[as]->time_base;
    }
    avformat_close_input(&fmt);
    const SourceProbe *raw = probe.get();
    probe_cache[key] = std::move(probe);
    return raw;
}

bool keyframe_at(const std::string &path, Micros t) {
    const SourceProbe *p = probe_source(path);
    if (!p)
        return false;
    if (t <= 1000)
        return true;
    for (Micros k : p->keys) {
        if (std::llabs(k - t) <= 40000)
            return true;
        if (k > t + 40000)
            break;
    }
    return false;
}

bool keyframe_exact(const std::string &path, Micros t) {
    const SourceProbe *p = probe_source(path);
    if (!p)
        return false;
    if (t <= 2000)
        return true;
    for (Micros k : p->keys) {
        if (std::llabs(k - t) <= 2000)
            return true;
        if (k > t + 2000)
            break;
    }
    return false;
}

Micros next_keyframe_after(const SourceProbe *p, Micros t) {
    if (!p)
        return -1;
    for (Micros k : p->keys)
        if (k > t + 2000)
            return k;
    return -1;
}

Micros keyframe_at_or_before(const SourceProbe *p, Micros t) {
    if (!p || p->keys.empty())
        return 0;
    Micros best = p->keys.front();
    for (Micros k : p->keys) {
        if (k <= t + 2000)
            best = k;
        else
            break;
    }
    return best;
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

AVCodecID codec_id_for_export(const std::string &name) {
    if (name == "libx264" || name.find("h264") != std::string::npos)
        return AV_CODEC_ID_H264;
    if (name == "libx265" || name.find("hevc") != std::string::npos || name.find("h265") != std::string::npos)
        return AV_CODEC_ID_HEVC;
    if (name == "prores_ks" || name == "prores" || name == "prores_aw")
        return AV_CODEC_ID_PRORES;
    return AV_CODEC_ID_NONE;
}

std::string copy_codec_label(AVCodecID id) {
    if (id == AV_CODEC_ID_HEVC)
        return "copy-hevc";
    if (id == AV_CODEC_ID_PRORES)
        return "copy-prores";
    return "copy-h264";
}

std::string lower_ext(const std::string &path) {
    const auto dot = path.rfind('.');
    std::string ext = dot == std::string::npos ? "" : path.substr(dot + 1);
    for (char &c : ext)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

bool fps_matches(AVRational a, int num, int den) {
    if (a.num <= 0 || a.den <= 0)
        return true;
    const double fa = av_q2d(a);
    const double fb = double(num) / double(den);
    return std::fabs(fa - fb) < 0.05;
}

bool pix_matches(const ExportSettings &s, const AVCodecParameters *par) {
    if (!par)
        return false;
    if (s.pix_fmt.empty()) {
        if (par->codec_id == AV_CODEC_ID_PRORES)
            return par->format == AV_PIX_FMT_YUV422P10LE || par->format == AV_PIX_FMT_YUV444P10LE ||
                   par->format == AV_PIX_FMT_YUVA444P10LE;
        return par->format == AV_PIX_FMT_YUV420P || par->format == AV_PIX_FMT_YUVJ420P ||
               par->format == AV_PIX_FMT_NONE;
    }
    return par->format == av_get_pix_fmt(s.pix_fmt.c_str());
}

bool colour_ok(const AVCodecParameters *par) {
    if (!par)
        return false;
    // Untagged or BT.709 / BT.601 SDR is safe to copy. HDR stays on the
    // re-encode path so tone mapping still runs.
    if (par->color_trc == AVCOL_TRC_SMPTE2084 || par->color_trc == AVCOL_TRC_ARIB_STD_B67)
        return false;
    return true;
}

bool source_matches_export(const SourceProbe *p, const Project &project, const ExportSettings &s, int fps_num,
                           int fps_den) {
    if (!p || !p->video)
        return false;
    if (p->rotation != 0)
        return false;
    if (p->video->width != project.width || p->video->height != project.height)
        return false;
    if (p->video->codec_id != codec_id_for_export(s.video_codec))
        return false;
    if (!pix_matches(s, p->video) || !colour_ok(p->video) || !fps_matches(p->fps, fps_num, fps_den))
        return false;
    if ((p->video->codec_id == AV_CODEC_ID_H264 || p->video->codec_id == AV_CODEC_ID_HEVC) &&
        p->video->extradata_size <= 0)
        return false;
    if (p->video->sample_aspect_ratio.num > 0 && p->video->sample_aspect_ratio.den > 0 &&
        av_cmp_q(p->video->sample_aspect_ratio, AVRational{1, 1}) != 0)
        return false;
    return true;
}

bool clip_audio_plain(const Clip &c) {
    if (c.kind != ClipKind::Media || c.path.empty() || is_sequence_path(c.path))
        return false;
    if (c.speed != 1.0 || c.hold > 0)
        return false;
    if (std::fabs(c.volume - 1.0) > 1e-6 || std::fabs(c.pan) > 1e-6)
        return false;
    if (c.transition > 0 || !c.effects.empty() || !c.keys.empty())
        return false;
    if (std::fabs(audio_gain_db(c)) > 1e-6)
        return false;
    return true;
}

struct AudioCopyPlan {
    bool copy = false;
    std::string path;
    Micros in = 0;
    Micros out = 0;
    const AVCodecParameters *par = nullptr;
    AVRational tb{1, 48000};
};

AudioCopyPlan plan_audio_copy(const Project &project, const ExportSettings &s, Micros start, Micros end) {
    AudioCopyPlan plan;
    if (!s.audio || (s.audio_codec != "aac" && s.audio_codec != "libfdk_aac"))
        return plan;
    if (s.loudnorm || s.loudness_target != 0)
        return plan;
    const Track *audio = nullptr;
    int audible_tracks = 0;
    for (const Track &tr : project.tracks) {
        if (tr.kind != TrackKind::Audio)
            continue;
        if (!project.audible(tr) || tr.clips.empty())
            continue;
        ++audible_tracks;
        audio = &tr;
        if (std::fabs(tr.volume - 1.0) > 1e-6 || tr.duck || tr.voice)
            return plan;
    }
    if (audible_tracks != 1 || !audio || audio->clips.size() != 1)
        return plan;
    const Clip &c = audio->clips.front();
    if (!clip_audio_plain(c))
        return plan;
    if (c.start > start + 1000 || c.end() + 1000 < end)
        return plan;
    const SourceProbe *p = probe_source(c.path);
    if (!p || !p->audio || p->audio->codec_id != AV_CODEC_ID_AAC)
        return plan;
    if (p->audio->sample_rate != 48000)
        return plan;
    if (p->audio->ch_layout.nb_channels != 2)
        return plan;
    plan.copy = true;
    plan.path = c.path;
    plan.in = c.in + (start - c.start);
    plan.out = c.in + (end - c.start);
    plan.par = p->audio;
    plan.tb = p->audio_tb;
    return plan;
}

struct SpanClip {
    Clip clip;
    Micros src_in = 0;
    Micros src_out = 0;
};

bool collect_spans(const Project &project, const Track *video, Micros start, Micros end, std::vector<SpanClip> &out) {
    Micros expect = start;
    for (const Clip &c : video->clips) {
        if (c.end() <= start || c.start >= end)
            continue;
        if (!clip_plain(project, c))
            return false;
        if (std::llabs(c.start - expect) > project.frame_time(1) && !(c.start <= start && expect == start))
            return false;
        SpanClip sc;
        sc.clip = c;
        const Micros from = std::max(c.start, start);
        const Micros to = std::min(c.end(), end);
        sc.src_in = c.source_time(from);
        sc.src_out = c.source_time(to);
        if (sc.src_out <= sc.src_in)
            return false;
        out.push_back(sc);
        expect = to;
    }
    if (out.empty())
        return false;
    if (std::llabs(expect - end) > project.frame_time(1))
        return false;
    return true;
}

Micros dts_us(const AVPacket *pkt, const AVStream *st) {
    const std::int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    if (ts == AV_NOPTS_VALUE)
        return INT64_MIN;
    Micros t = av_rescale_q(ts, st->time_base, AVRational{1, 1000000});
    if (st->start_time != AV_NOPTS_VALUE)
        t -= av_rescale_q(st->start_time, st->time_base, AVRational{1, 1000000});
    return t;
}

void rebase_packet(AVPacket *pkt, const AVStream *ist, AVRational out_tb, Micros src_origin, Micros timeline) {
    Micros pt = packet_pts_us(pkt, ist);
    Micros dt = dts_us(pkt, ist);
    if (pt == INT64_MIN)
        pt = dt;
    if (dt == INT64_MIN)
        dt = pt;
    const Micros rel_pts = timeline + (pt - src_origin);
    const Micros rel_dts = timeline + (dt - src_origin);
    pkt->pts = av_rescale_q(rel_pts, AVRational{1, 1000000}, out_tb);
    pkt->dts = av_rescale_q(rel_dts, AVRational{1, 1000000}, out_tb);
    if (pkt->duration > 0)
        pkt->duration = av_rescale_q(pkt->duration, ist->time_base, out_tb);
}

void force_monotonic(AVPacket *pkt, std::int64_t &last_dts) {
    if (pkt->dts == AV_NOPTS_VALUE)
        pkt->dts = pkt->pts;
    if (pkt->pts == AV_NOPTS_VALUE)
        pkt->pts = pkt->dts;
    if (last_dts != INT64_MIN && pkt->dts <= last_dts) {
        const std::int64_t bump = last_dts + 1 - pkt->dts;
        pkt->dts += bump;
        pkt->pts += bump;
    }
    if (pkt->pts < pkt->dts)
        pkt->pts = pkt->dts;
    last_dts = pkt->dts;
}

bool copy_video_range(CopyMuxer &mux, const std::string &path, Micros from, Micros to, Micros src_origin, Micros timeline,
                      const AVCodecParameters *src_par, bool inject_params, std::int64_t &last_dts, std::int64_t &frames) {
    AVFormatContext *in = nullptr;
    check(open_media_input(&in, path), "smart copy open");
    check(avformat_find_stream_info(in, nullptr), "smart copy probe");
    const int vs = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        avformat_close_input(&in);
        throw AvError("smart copy: no video");
    }
    AVStream *ist = in->streams[vs];
    std::int64_t seek = av_rescale_q(from, AVRational{1, 1000000}, ist->time_base);
    if (ist->start_time != AV_NOPTS_VALUE)
        seek += ist->start_time;
    av_seek_frame(in, vs, seek, AVSEEK_FLAG_BACKWARD);
    AVPacket *pkt = av_packet_alloc();
    bool first = true;
    bool saw_end = false;
    int after_end = 0;
    const AVRational out_tb = mux.video_time_base();
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index != vs) {
            av_packet_unref(pkt);
            continue;
        }
        const Micros pt = packet_pts_us(pkt, ist);
        if (pt == INT64_MIN) {
            av_packet_unref(pkt);
            continue;
        }
        if (pt + 1000 < from) {
            av_packet_unref(pkt);
            continue;
        }
        if (pt >= to - 1000) {
            av_packet_unref(pkt);
            saw_end = true;
            if (++after_end > 8)
                break;
            continue;
        }
        if (saw_end)
            after_end = 0;
        if (first && !(pkt->flags & AV_PKT_FLAG_KEY) && from > 1000) {
            av_packet_unref(pkt);
            av_packet_free(&pkt);
            avformat_close_input(&in);
            throw AvError("smart copy: copy range is not a keyframe");
        }
        if (first && inject_params && src_par && !prepend_codec_params(pkt, src_par))
            throw AvError("smart copy: source parameter sets");
        first = false;
        rebase_packet(pkt, ist, out_tb, src_origin, timeline);
        force_monotonic(pkt, last_dts);
        mux.video_packet(pkt);
        av_packet_unref(pkt);
        ++frames;
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
    return frames > 0;
}

bool encode_video_range(CopyMuxer &mux, const std::string &path, Micros from, Micros to, Micros src_origin, Micros timeline,
                        int fps_num, int fps_den, const ExportSettings &s, const AVCodecParameters *src_par,
                        std::int64_t &last_dts, std::int64_t &frames) {
    if (to <= from)
        return true;
    const AVCodecID id = src_par ? src_par->codec_id : AV_CODEC_ID_H264;
    const char *enc_name = id == AV_CODEC_ID_HEVC ? "libx265" : id == AV_CODEC_ID_PRORES ? "prores_ks" : "libx264";
    const AVCodec *codec = avcodec_find_encoder_by_name(enc_name);
    if (!codec)
        throw AvError(std::string("smart copy: no encoder ") + enc_name);
    AVCodecContext *enc = avcodec_alloc_context3(codec);
    enc->width = src_par->width;
    enc->height = src_par->height;
    enc->pix_fmt = AVPixelFormat(src_par->format);
    if (enc->pix_fmt == AV_PIX_FMT_NONE)
        enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->time_base = AVRational{fps_den, fps_num};
    enc->framerate = AVRational{fps_num, fps_den};
    enc->gop_size = std::max(1, int(std::lround(2.0 * fps_num / fps_den)));
    enc->max_b_frames = 0;  // keep boundary packets in decode order
    enc->sample_aspect_ratio = AVRational{1, 1};
    enc->color_range = AVColorRange(src_par->color_range);
    enc->colorspace = AVColorSpace(src_par->color_space);
    enc->color_primaries = AVColorPrimaries(src_par->color_primaries);
    enc->color_trc = AVColorTransferCharacteristic(src_par->color_trc);
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    enc->thread_count = int(std::max(1u, std::thread::hardware_concurrency()));
    if (id == AV_CODEC_ID_H264) {
        av_opt_set(enc->priv_data, "preset", s.speed.c_str(), 0);
        av_opt_set_int(enc->priv_data, "crf", s.crf, 0);
        av_opt_set(enc->priv_data, "x264-params", "bframes=0:open-gop=0", 0);
    } else if (id == AV_CODEC_ID_HEVC) {
        av_opt_set(enc->priv_data, "preset", s.speed.c_str(), 0);
        av_opt_set_int(enc->priv_data, "crf", s.crf, 0);
        av_opt_set(enc->priv_data, "x265-params", "log-level=error:bframes=0:open-gop=0", 0);
    } else if (id == AV_CODEC_ID_PRORES) {
        av_opt_set(enc->priv_data, "profile", s.profile.empty() ? "standard" : s.profile.c_str(), 0);
    }
    if (avcodec_open2(enc, codec, nullptr) < 0) {
        avcodec_free_context(&enc);
        throw AvError("smart copy: boundary encoder");
    }
    AVCodecParameters *enc_par = avcodec_parameters_alloc();
    avcodec_parameters_from_context(enc_par, enc);

    VideoSource src(path);
    AVPacket *pkt = av_packet_alloc();
    const AVRational out_tb = mux.video_time_base();
    const std::int64_t first = std::llround(double(from) * fps_num / (double(kSecond) * fps_den));
    const std::int64_t last = std::llround(double(to) * fps_num / (double(kSecond) * fps_den));
    bool first_pkt = true;
    auto drain = [&](bool flush) {
        if (flush)
            check(avcodec_send_frame(enc, nullptr), "smart copy boundary flush");
        for (;;) {
            const int ret = avcodec_receive_packet(enc, pkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            check(ret, "smart copy boundary packet");
            packet_to_avcc(pkt, id);
            if (first_pkt && !prepend_codec_params(pkt, enc_par))
                throw AvError("smart copy: boundary parameter sets");
            first_pkt = false;
            const Micros clip_off = from - src_origin;
            const Micros rel_pts = timeline + clip_off + av_rescale(pkt->pts, kSecond * fps_den, fps_num);
            const Micros rel_dts =
                timeline + clip_off +
                av_rescale(pkt->dts == AV_NOPTS_VALUE ? pkt->pts : pkt->dts, kSecond * fps_den, fps_num);
            pkt->pts = av_rescale_q(rel_pts, AVRational{1, 1000000}, out_tb);
            pkt->dts = av_rescale_q(rel_dts, AVRational{1, 1000000}, out_tb);
            pkt->duration = av_rescale_q(1, AVRational{fps_den, fps_num}, out_tb);
            force_monotonic(pkt, last_dts);
            mux.video_packet(pkt);
            av_packet_unref(pkt);
            ++frames;
        }
    };
    for (std::int64_t k = first; k < last; ++k) {
        const Micros t = from + av_rescale(k - first, kSecond * fps_den, fps_num);
        const AVFrame *raw = src.frame_at(std::min(t, to - 1));
        if (!raw)
            throw AvError("smart copy: missing boundary frame");
        FramePtr f = make_frame();
        f->width = enc->width;
        f->height = enc->height;
        f->format = enc->pix_fmt;
        check(av_frame_get_buffer(f.get(), 0), "smart copy boundary buffer");
        if (raw->format == enc->pix_fmt && raw->width == enc->width && raw->height == enc->height) {
            av_frame_copy(f.get(), raw);
        } else {
            SwsContext *sws = sws_getContext(raw->width, raw->height, AVPixelFormat(raw->format), enc->width, enc->height,
                                             enc->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws)
                throw AvError("smart copy: swscale");
            sws_scale(sws, raw->data, raw->linesize, 0, raw->height, f->data, f->linesize);
            sws_freeContext(sws);
        }
        f->pts = k - first;
        f->pict_type = (k == first) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        check(avcodec_send_frame(enc, f.get()), "smart copy boundary frame");
        drain(false);
    }
    drain(true);
    av_packet_free(&pkt);
    avcodec_parameters_free(&enc_par);
    avcodec_free_context(&enc);
    return true;
}

bool copy_aac_range(CopyMuxer &mux, const AudioCopyPlan &plan, Micros start, Micros end, std::int64_t &last_dts) {
    AVFormatContext *in = nullptr;
    check(open_media_input(&in, plan.path), "smart copy audio open");
    check(avformat_find_stream_info(in, nullptr), "smart copy audio probe");
    const int as = av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (as < 0) {
        avformat_close_input(&in);
        throw AvError("smart copy: no audio");
    }
    AVStream *ist = in->streams[as];
    std::int64_t seek = av_rescale_q(plan.in, AVRational{1, 1000000}, ist->time_base);
    if (ist->start_time != AV_NOPTS_VALUE)
        seek += ist->start_time;
    av_seek_frame(in, as, seek, AVSEEK_FLAG_BACKWARD);
    AVPacket *pkt = av_packet_alloc();
    const AVRational out_tb = mux.audio_time_base();
    bool any = false;
    Micros first_pts = INT64_MAX;
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index != as) {
            av_packet_unref(pkt);
            continue;
        }
        const Micros pt = packet_pts_us(pkt, ist);
        if (pt == INT64_MIN) {
            av_packet_unref(pkt);
            continue;
        }
        if (pt + 500 < plan.in) {
            av_packet_unref(pkt);
            continue;
        }
        if (pt >= plan.out - 500) {
            av_packet_unref(pkt);
            break;
        }
        if (!any)
            first_pts = pt;
        any = true;
        rebase_packet(pkt, ist, out_tb, plan.in, 0);
        force_monotonic(pkt, last_dts);
        mux.audio_packet(pkt);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
    (void)start;
    (void)end;
    if (!any)
        return false;
    // Clean packet boundary: the first copied packet sits on the in-point.
    if (plan.in > 1000 && std::llabs(first_pts - plan.in) > 25000)
        return false;
    return true;
}

std::string smart_loudness_post(const Project &project, const ExportSettings &s, Micros start, Micros end,
                               ExportResult &r) {
    const double target = s.loudness_target != 0 ? s.loudness_target : s.loudnorm ? -14.0 : 0.0;
    if (!s.audio || target == 0)
        return {};
    r.loudness_before = measure_project(project, start, end, s.progress);
    if (!r.loudness_before.valid)
        return {};
    std::string post = loudness_filter(r.loudness_before, target, s.true_peak);
    double extra = 0;
    for (int pass = 0; pass < 2 && post.find("alimiter") != std::string::npos; ++pass) {
        const Loudness got = measure_project(project, start, end, s.progress, post);
        if (!got.valid || std::fabs(got.integrated - target) < 0.3)
            break;
        extra += target - got.integrated;
        post = loudness_filter(r.loudness_before, target, s.true_peak, extra);
    }
    return post;
}

void encode_mixed_audio(CopyMuxer &mux, const Project &project, Micros start, Micros end, const std::string &post = {}) {
    AudioMixer mix(project, mux.audio_format(), mux.audio_frame_size(), post);
    mix.seek(start);
    const std::int64_t total = av_rescale(end - start, 48000, kSecond);
    std::int64_t done = 0;
    while (done < total) {
        FramePtr a = mix.next();
        a->pts = done;
        done += a->nb_samples;
        mux.audio_frame(a.get());
    }
}

// Round 4 / 5C: stream-copy matching H.264 / HEVC / ProRes. In/Out ranges,
// soft subtitles and chapters stay on this path. Mid-GOP cuts re-encode
// only the boundary GOPs. Audio copies AAC when the mix is untouched.
bool try_smart_copy(const Project &project, const ExportSettings &s, Micros start, Micros end, int fps_num, int fps_den,
                    const std::string &tmp, ExportResult &r) {
    if (const char *off = std::getenv("LVE_NO_SMART_COPY"); off && *off == '1')
        return false;
    if (!s.video)
        return false;
    const AVCodecID want = codec_id_for_export(s.video_codec);
    if (want != AV_CODEC_ID_H264 && want != AV_CODEC_ID_HEVC && want != AV_CODEC_ID_PRORES)
        return false;
    // Loudness rewrites audio only; video can still stream-copy.
    if (!s.lut.empty() || (s.lut_from_project && !project.output_lut.empty()))
        return false;
    if (project.precision > 8 && want == AV_CODEC_ID_H264)
        return false;
    const bool burn = (s.captions == CaptionExport::Burn || s.captions == CaptionExport::Both) && !caption_cues(project).empty();
    if (burn)
        return false;
    const std::string ext = lower_ext(s.path);
    if (want == AV_CODEC_ID_PRORES) {
        if (ext != "mov")
            return false;
    } else if (ext != "mp4" && ext != "mov" && ext != "m4v") {
        return false;
    }
    if (s.width > 0 && s.width != project.width)
        return false;
    if (s.height > 0 && s.height != project.height)
        return false;
    if (s.fps_num > 0 && (s.fps_num != project.fps_num || s.fps_den != project.fps_den))
        return false;

    const Track *video = nullptr;
    for (const Track &tr : project.tracks) {
        if (tr.hidden)
            continue;
        if (tr.kind == TrackKind::Overlay && !tr.clips.empty() && !tr.captions)
            return false;
        if (tr.kind == TrackKind::Overlay && tr.captions && s.captions != CaptionExport::Soft &&
            s.captions != CaptionExport::None && !tr.clips.empty())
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

    std::vector<SpanClip> spans;
    if (!collect_spans(project, video, start, end, spans))
        return false;

    const SourceProbe *first_probe = probe_source(spans.front().clip.path);
    if (!source_matches_export(first_probe, project, s, fps_num, fps_den))
        return false;
    for (const SpanClip &sc : spans) {
        const SourceProbe *p = probe_source(sc.clip.path);
        if (!source_matches_export(p, project, s, fps_num, fps_den))
            return false;
        if (p->video->codec_id != first_probe->video->codec_id)
            return false;
        if (p->video->profile != first_probe->video->profile && first_probe->video->profile >= 0 && p->video->profile >= 0)
            return false;
        if (p->video->format != first_probe->video->format)
            return false;
    }

    bool need_partial = false;
    bool any_copy = false;
    for (const SpanClip &sc : spans) {
        const bool in_kf = keyframe_at(sc.clip.path, sc.src_in);
        const SourceProbe *p = probe_source(sc.clip.path);
        const Micros next = next_keyframe_after(p, sc.src_in);
        const Micros last_kf = keyframe_at_or_before(p, sc.src_out - 1);
        if (!in_kf)
            need_partial = true;
        if (sc.src_out + 1000 < (p->duration > 0 ? p->duration : sc.src_out) && !keyframe_at(sc.clip.path, sc.src_out) &&
            last_kf + 2000 < sc.src_out)
            need_partial = true;
        if (in_kf)
            any_copy = true;
        else if (next > 0 && next + 1000 < sc.src_out)
            any_copy = true;
        // HEVC partial splice is only attempted when extradata is present.
        if (need_partial && p->video->codec_id == AV_CODEC_ID_HEVC && p->video->extradata_size <= 0)
            return false;
        if (need_partial && p->video->codec_id == AV_CODEC_ID_PRORES)
            need_partial = !in_kf;  // all-intra: a non-key in-point still re-encodes that span
    }
    if (need_partial && !any_copy && spans.size() == 1) {
        // A single short mid-GOP span with nothing to copy: the normal
        // compositor path is the safe full re-encode.
        const SpanClip &sc = spans.front();
        const SourceProbe *p = probe_source(sc.clip.path);
        const Micros next = next_keyframe_after(p, sc.src_in);
        if (next < 0 || next >= sc.src_out)
            return false;
    }

    AudioCopyPlan audio = plan_audio_copy(project, s, start, end);

    CopyMuxOptions mo;
    mo.video = first_probe->video;
    mo.video_tb = first_probe->video_tb;
    mo.fps = AVRational{fps_num, fps_den};
    if (s.audio) {
        if (audio.copy) {
            mo.audio_copy = audio.par;
            mo.audio_copy_tb = audio.tb;
        } else {
            mo.encode_audio = true;
            mo.audio_codec = s.audio_codec;
            mo.audio_bitrate = s.audio_bitrate;
        }
    }
    if (s.captions == CaptionExport::Soft) {
        auto cues = caption_cues(project);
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
            mo.subtitle_codec = subtitle_codec_for_path(s.path);
            mo.subtitles = std::move(clipped);
        }
    }
    if (s.chapters && !project.markers.empty()) {
        mo.chapters = project.markers;
        mo.chapter_origin = start;
        mo.chapter_end = end;
    }

    std::int64_t frames = 0;
    bool partial = false;
    try {
        CopyMuxer mux(tmp, mo);
        Micros timeline = 0;
        std::int64_t last_dts = INT64_MIN;
        bool inject = false;
        if (s.progress && !s.progress(0))
            throw AvError("cancelled");
        for (const SpanClip &sc : spans) {
            const SourceProbe *p = probe_source(sc.clip.path);
            const bool in_kf = keyframe_at(sc.clip.path, sc.src_in);
            Micros copy_from = sc.src_in;
            Micros copy_to = sc.src_out;
            if (!in_kf) {
                const Micros next = next_keyframe_after(p, sc.src_in);
                if (next < 0 || next >= sc.src_out) {
                    encode_video_range(mux, sc.clip.path, sc.src_in, sc.src_out, sc.src_in, timeline, fps_num, fps_den, s,
                                       p->video, last_dts, frames);
                    partial = true;
                    inject = true;
                    timeline += sc.src_out - sc.src_in;
                    continue;
                }
                encode_video_range(mux, sc.clip.path, sc.src_in, next, sc.src_in, timeline, fps_num, fps_den, s, p->video,
                                   last_dts, frames);
                partial = true;
                inject = true;
                copy_from = next;
            }
            Micros trail_from = copy_to;
            if (!keyframe_at(sc.clip.path, sc.src_out) && sc.src_out + 2000 < (p->duration > 0 ? p->duration : sc.src_out + 1)) {
                const Micros last_kf = keyframe_at_or_before(p, sc.src_out - 1);
                if (last_kf > copy_from + 2000)
                    trail_from = last_kf;
                else if (last_kf >= copy_from)
                    trail_from = copy_from;
            } else if (!keyframe_at(sc.clip.path, sc.src_out)) {
                // Out-point at EOF: copy through the last complete packet.
                trail_from = copy_to;
            }
            if (trail_from > copy_from + 1000) {
                copy_video_range(mux, sc.clip.path, copy_from, trail_from, sc.src_in, timeline, p->video, inject, last_dts,
                                 frames);
                inject = false;
            }
            if (trail_from + 1000 < copy_to) {
                encode_video_range(mux, sc.clip.path, trail_from, copy_to, sc.src_in, timeline, fps_num, fps_den, s, p->video,
                                   last_dts, frames);
                partial = true;
                inject = true;
            }
            timeline += sc.src_out - sc.src_in;
            if (s.progress && end > start && !s.progress(std::clamp(double(timeline) / double(end - start), 0.0, 0.99)))
                throw AvError("cancelled");
        }
        if (s.audio) {
            if (audio.copy) {
                std::int64_t adts = INT64_MIN;
                if (!copy_aac_range(mux, audio, start, end, adts)) {
                    throw AvError("smart copy: AAC packet boundary");
                }
            } else if (mux.encoding_audio()) {
                const std::string post = smart_loudness_post(project, s, start, end, r);
                encode_mixed_audio(mux, project, start, end, post);
                if (s.audio && (s.loudnorm || s.loudness_target != 0) && r.loudness_before.valid)
                    r.loudness_after = measure_project(project, start, end, {}, post);
            }
        }
        mux.finish();
    } catch (const AvError &e) {
        g_unlink(tmp.c_str());
        if (std::string(e.what()) == "cancelled")
            r.cancelled = true;
        return false;
    } catch (...) {
        g_unlink(tmp.c_str());
        throw;
    }
    r.frames = long(frames);
    r.smart_copy = true;
    r.partial_smart = partial;
    r.audio_copy = audio.copy;
    if (s.audio && (s.loudnorm || s.loudness_target != 0) && r.loudness_before.valid && !r.loudness_after.valid)
        r.loudness_after = measure_project(project, start, end, {},
                                           loudness_filter(r.loudness_before,
                                                           s.loudness_target != 0 ? s.loudness_target : -14.0,
                                                           s.true_peak));
    r.video_codec = partial ? (want == AV_CODEC_ID_HEVC ? "partial-hevc" : want == AV_CODEC_ID_PRORES ? "partial-prores"
                                                                                                   : "partial-h264")
                            : copy_codec_label(want);
    r.width = project.width;
    r.height = project.height;
    r.seconds_of_video = double(end - start) / kSecond;
    if (s.progress && !s.progress(1)) {
        g_unlink(tmp.c_str());
        r.cancelled = true;
        r.smart_copy = false;
        return false;
    }
    return frames > 0;
}

struct MixSpan {
    Micros start = 0, end = 0;
    bool copy = false;
    Clip clip;
    Micros src_in = 0, src_out = 0;
};

bool time_copyable(const Project &project, const ExportSettings &s, Micros t, int fps_num, int fps_den, Clip &out) {
    const auto layers = project.layers_at(t);
    const Clip *media = nullptr;
    int media_n = 0;
    for (const Layer &l : layers) {
        if (!l.clip)
            continue;
        if (l.outgoing)
            return false;
        if (l.clip->kind == ClipKind::Text || l.clip->kind == ClipKind::Image || l.clip->kind == ClipKind::Adjust)
            return false;
        if (l.clip->kind == ClipKind::Media) {
            ++media_n;
            media = l.clip;
        } else {
            return false;
        }
    }
    if (media_n != 1 || !media)
        return false;
    if (!clip_plain(project, *media))
        return false;
    if (const Track *tr = project.track_of(media->id); tr && !tr->lut.empty())
        return false;
    const SourceProbe *p = probe_source(media->path);
    if (!source_matches_export(p, project, s, fps_num, fps_den))
        return false;
    out = *media;
    return true;
}

bool encode_composited_range(CopyMuxer &mux, const Project &project, const ExportSettings &s, Micros from, Micros to,
                             Micros timeline, int fps_num, int fps_den, const AVCodecParameters *src_par,
                             std::int64_t &last_dts, std::int64_t &frames) {
    if (to <= from)
        return true;
    const AVCodecID id = src_par ? src_par->codec_id : AV_CODEC_ID_H264;
    const char *enc_name = id == AV_CODEC_ID_HEVC ? "libx265" : id == AV_CODEC_ID_PRORES ? "prores_ks" : "libx264";
    const AVCodec *codec = avcodec_find_encoder_by_name(enc_name);
    if (!codec)
        throw AvError(std::string("segment smart: no encoder ") + enc_name);
    AVCodecContext *enc = avcodec_alloc_context3(codec);
    enc->width = src_par->width;
    enc->height = src_par->height;
    enc->pix_fmt = AVPixelFormat(src_par->format);
    if (enc->pix_fmt == AV_PIX_FMT_NONE)
        enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->time_base = AVRational{fps_den, fps_num};
    enc->framerate = AVRational{fps_num, fps_den};
    enc->gop_size = std::max(1, int(std::lround(2.0 * fps_num / fps_den)));
    enc->max_b_frames = 0;
    enc->sample_aspect_ratio = AVRational{1, 1};
    enc->color_range = AVColorRange(src_par->color_range);
    enc->colorspace = AVColorSpace(src_par->color_space);
    enc->color_primaries = AVColorPrimaries(src_par->color_primaries);
    enc->color_trc = AVColorTransferCharacteristic(src_par->color_trc);
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    enc->thread_count = int(std::max(1u, std::thread::hardware_concurrency()));
    if (id == AV_CODEC_ID_H264) {
        av_opt_set(enc->priv_data, "preset", s.speed.c_str(), 0);
        av_opt_set_int(enc->priv_data, "crf", s.crf, 0);
        av_opt_set(enc->priv_data, "x264-params", "bframes=0:open-gop=0", 0);
    } else if (id == AV_CODEC_ID_HEVC) {
        av_opt_set(enc->priv_data, "preset", s.speed.c_str(), 0);
        av_opt_set_int(enc->priv_data, "crf", s.crf, 0);
        av_opt_set(enc->priv_data, "x265-params", "log-level=error:bframes=0:open-gop=0", 0);
    } else if (id == AV_CODEC_ID_PRORES) {
        const char *prof = s.profile.empty() ? "standard" : s.profile.c_str();
        if (av_opt_set(enc->priv_data, "profile", prof, 0) < 0)
            av_opt_set_int(enc->priv_data, "profile", 2, 0);
        av_opt_set(enc->priv_data, "vendor", "apl0", 0);
    }
    if (avcodec_open2(enc, codec, nullptr) < 0) {
        avcodec_free_context(&enc);
        throw AvError("segment smart: encoder");
    }
    AVCodecParameters *enc_par = avcodec_parameters_alloc();
    avcodec_parameters_from_context(enc_par, enc);

    CompositorOptions co;
    co.out_format = enc->pix_fmt;
    co.keep_window = kSecond / 2;
    co.frame_cache_mb = 0;
    export_working_space(project, s, co.depth, co.chroma);
    co.ram_grade = co.depth <= 8;
    co.output_lut = !s.lut.empty() ? s.lut : s.lut_from_project ? project.output_lut : std::string();
    Compositor comp(project, co);

    AVPacket *pkt = av_packet_alloc();
    const AVRational out_tb = mux.video_time_base();
    const std::int64_t first = std::llround(double(from) * fps_num / (double(kSecond) * fps_den));
    const std::int64_t last = std::llround(double(to) * fps_num / (double(kSecond) * fps_den));
    bool first_pkt = true;
    auto drain = [&](bool flush) {
        if (flush)
            check(avcodec_send_frame(enc, nullptr), "segment smart flush");
        for (;;) {
            const int ret = avcodec_receive_packet(enc, pkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            check(ret, "segment smart packet");
            packet_to_avcc(pkt, id);
            if (first_pkt && !prepend_codec_params(pkt, enc_par))
                throw AvError("segment smart: parameter sets");
            first_pkt = false;
            const Micros rel_pts = timeline + av_rescale(pkt->pts, kSecond * fps_den, fps_num);
            const Micros rel_dts =
                timeline + av_rescale(pkt->dts == AV_NOPTS_VALUE ? pkt->pts : pkt->dts, kSecond * fps_den, fps_num);
            pkt->pts = av_rescale_q(rel_pts, AVRational{1, 1000000}, out_tb);
            pkt->dts = av_rescale_q(rel_dts, AVRational{1, 1000000}, out_tb);
            pkt->duration = av_rescale_q(1, AVRational{fps_den, fps_num}, out_tb);
            force_monotonic(pkt, last_dts);
            mux.video_packet(pkt);
            av_packet_unref(pkt);
            ++frames;
        }
    };
    SwsContext *sws = nullptr;
    for (std::int64_t k = first; k < last; ++k) {
        const Micros t = from + av_rescale(k - first, kSecond * fps_den, fps_num);
        FramePtr raw = comp.render(std::min(t, to - 1));
        if (!raw)
            throw AvError("segment smart: missing composite");
        FramePtr f = make_frame();
        f->width = enc->width;
        f->height = enc->height;
        f->format = enc->pix_fmt;
        check(av_frame_get_buffer(f.get(), 0), "segment smart buffer");
        if (raw->format == enc->pix_fmt && raw->width == enc->width && raw->height == enc->height) {
            av_frame_copy(f.get(), raw.get());
        } else {
            sws = sws_getCachedContext(sws, raw->width, raw->height, AVPixelFormat(raw->format), enc->width, enc->height,
                                       enc->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws)
                throw AvError("segment smart: swscale");
            sws_scale(sws, raw->data, raw->linesize, 0, raw->height, f->data, f->linesize);
        }
        f->pts = k - first;
        f->pict_type = (k == first) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        check(avcodec_send_frame(enc, f.get()), "segment smart frame");
        drain(false);
    }
    drain(true);
    sws_freeContext(sws);
    av_packet_free(&pkt);
    avcodec_parameters_free(&enc_par);
    avcodec_free_context(&enc);
    return true;
}

// Round 6C: copy plain spans and re-encode only the stretches that need the
// compositor (titles, grades, extra tracks, GOP edges).
bool try_segment_smart(const Project &project, const ExportSettings &s, Micros start, Micros end, int fps_num,
                       int fps_den, const std::string &tmp, ExportResult &r) {
    if (const char *off = std::getenv("LVE_NO_SMART_COPY"); off && *off == '1')
        return false;
    if (!s.video)
        return false;
    const AVCodecID want = codec_id_for_export(s.video_codec);
    if (want != AV_CODEC_ID_H264 && want != AV_CODEC_ID_HEVC && want != AV_CODEC_ID_PRORES)
        return false;
    // Loudness rewrites audio only; video can still stream-copy.
    if (!s.lut.empty() || (s.lut_from_project && !project.output_lut.empty()))
        return false;
    if (project.precision > 8 && want == AV_CODEC_ID_H264)
        return false;
    const bool burn = (s.captions == CaptionExport::Burn || s.captions == CaptionExport::Both) && !caption_cues(project).empty();
    if (burn)
        return false;
    const std::string ext = lower_ext(s.path);
    if (want == AV_CODEC_ID_PRORES) {
        if (ext != "mov")
            return false;
    } else if (ext != "mp4" && ext != "mov" && ext != "m4v") {
        return false;
    }
    if (s.width > 0 && s.width != project.width)
        return false;
    if (s.height > 0 && s.height != project.height)
        return false;
    if (s.fps_num > 0 && (s.fps_num != project.fps_num || s.fps_den != project.fps_den))
        return false;

    std::vector<Micros> cuts;
    cuts.push_back(start);
    cuts.push_back(end);
    for (const Track &tr : project.tracks) {
        if (tr.hidden || !tr.picture())
            continue;
        for (const Clip &c : tr.clips) {
            if (c.end() <= start || c.start >= end)
                continue;
            cuts.push_back(std::clamp(c.start, start, end));
            cuts.push_back(std::clamp(c.end(), start, end));
            if (c.transition > 0) {
                cuts.push_back(std::clamp(c.start + c.transition, start, end));
                const Micros lead = project.transition_lead(c);
                if (lead > 0)
                    cuts.push_back(std::clamp(c.start - lead, start, end));
            }
        }
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    std::vector<MixSpan> spans;
    for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
        if (cuts[i + 1] <= cuts[i])
            continue;
        MixSpan sp;
        sp.start = cuts[i];
        sp.end = cuts[i + 1];
        const Micros mid = sp.start + (sp.end - sp.start) / 2;
        Clip media;
        sp.copy = time_copyable(project, s, mid, fps_num, fps_den, media);
        if (sp.copy) {
            sp.clip = media;
            sp.src_in = media.source_time(sp.start);
            sp.src_out = media.source_time(sp.end);
        }
        if (!spans.empty() && spans.back().copy == sp.copy && (!sp.copy || spans.back().clip.id == sp.clip.id) &&
            std::llabs(spans.back().end - sp.start) <= 1) {
            spans.back().end = sp.end;
            if (sp.copy)
                spans.back().src_out = sp.src_out;
        } else {
            spans.push_back(sp);
        }
    }

    // GOP-align copy spans: incomplete GOPs at the edges become render spans.
    std::vector<MixSpan> aligned;
    for (MixSpan sp : spans) {
        if (!sp.copy) {
            aligned.push_back(sp);
            continue;
        }
        const SourceProbe *p = probe_source(sp.clip.path);
        Micros copy_from = sp.src_in;
        Micros copy_to = sp.src_out;
        Micros tl = sp.start;
        if (!keyframe_exact(sp.clip.path, sp.src_in)) {
            const Micros next = next_keyframe_after(p, sp.src_in);
            if (next < 0 || next >= sp.src_out) {
                sp.copy = false;
                aligned.push_back(sp);
                continue;
            }
            MixSpan head = sp;
            head.copy = false;
            head.end = sp.start + (next - sp.src_in);
            aligned.push_back(head);
            tl = head.end;
            copy_from = next;
        }
        Micros trail_from = copy_to;
        if (!keyframe_exact(sp.clip.path, sp.src_out) &&
            sp.src_out + 2000 < (p->duration > 0 ? p->duration : sp.src_out + 1)) {
            const Micros last_kf = keyframe_at_or_before(p, sp.src_out - 1);
            if (last_kf > copy_from + 2000)
                trail_from = last_kf;
            else if (last_kf >= copy_from)
                trail_from = copy_from;
        }
        if (trail_from > copy_from + 1000) {
            MixSpan mid = sp;
            mid.start = tl;
            mid.end = tl + (trail_from - copy_from);
            mid.src_in = copy_from;
            mid.src_out = trail_from;
            aligned.push_back(mid);
            tl = mid.end;
        }
        if (trail_from + 1000 < copy_to) {
            MixSpan tail = sp;
            tail.copy = false;
            tail.start = tl;
            tail.end = sp.end;
            aligned.push_back(tail);
        }
    }
    spans.swap(aligned);
    std::vector<MixSpan> merged;
    for (const MixSpan &sp : spans) {
        if (!merged.empty() && !merged.back().copy && !sp.copy && std::llabs(merged.back().end - sp.start) <= 1) {
            merged.back().end = sp.end;
        } else {
            merged.push_back(sp);
        }
    }
    spans.swap(merged);

    bool any_copy = false, any_render = false;
    const SourceProbe *mux_probe = nullptr;
    for (const MixSpan &sp : spans) {
        if (sp.copy) {
            any_copy = true;
            if (!mux_probe)
                mux_probe = probe_source(sp.clip.path);
        } else {
            any_render = true;
        }
    }
    if (!any_copy) {
        if (std::getenv("LVE_EXPORT_DEBUG"))
            std::fprintf(stderr, "segment smart: no copyable span (%zu spans)\n", spans.size());
        return false;
    }
    if (!mux_probe || !mux_probe->video)
        return false;
    if (!any_render) {
        // Fully copyable: the dedicated smart-copy path already ran.
        return false;
    }

    AudioCopyPlan audio = plan_audio_copy(project, s, start, end);
    CopyMuxOptions mo;
    mo.video = mux_probe->video;
    mo.video_tb = mux_probe->video_tb;
    mo.fps = AVRational{fps_num, fps_den};
    if (s.audio) {
        if (audio.copy) {
            mo.audio_copy = audio.par;
            mo.audio_copy_tb = audio.tb;
        } else {
            mo.encode_audio = true;
            mo.audio_codec = s.audio_codec;
            mo.audio_bitrate = s.audio_bitrate;
        }
    }
    if (s.captions == CaptionExport::Soft) {
        auto cues = caption_cues(project);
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
            mo.subtitle_codec = subtitle_codec_for_path(s.path);
            mo.subtitles = std::move(clipped);
        }
    }
    if (s.chapters && !project.markers.empty()) {
        mo.chapters = project.markers;
        mo.chapter_origin = start;
        mo.chapter_end = end;
    }

    std::int64_t frames = 0;
    try {
        CopyMuxer mux(tmp, mo);
        Micros timeline = 0;
        std::int64_t last_dts = INT64_MIN;
        bool inject = true;
        if (s.progress && !s.progress(0))
            throw AvError("cancelled");
        for (const MixSpan &sp : spans) {
            if (sp.copy) {
                const SourceProbe *p = probe_source(sp.clip.path);
                copy_video_range(mux, sp.clip.path, sp.src_in, sp.src_out, sp.src_in, timeline, p->video, inject, last_dts,
                                 frames);
                inject = false;
            } else {
                encode_composited_range(mux, project, s, sp.start, sp.end, timeline, fps_num, fps_den, mux_probe->video,
                                        last_dts, frames);
                inject = true;
            }
            timeline += sp.end - sp.start;
            if (s.progress && end > start && !s.progress(std::clamp(double(timeline) / double(end - start), 0.0, 0.99)))
                throw AvError("cancelled");
        }
        if (s.audio) {
            if (audio.copy) {
                std::int64_t adts = INT64_MIN;
                if (!copy_aac_range(mux, audio, start, end, adts))
                    throw AvError("segment smart: AAC packet boundary");
            } else if (mux.encoding_audio()) {
                const std::string post = smart_loudness_post(project, s, start, end, r);
                encode_mixed_audio(mux, project, start, end, post);
                if (s.audio && (s.loudnorm || s.loudness_target != 0) && r.loudness_before.valid)
                    r.loudness_after = measure_project(project, start, end, {}, post);
            }
        }
        mux.finish();
    } catch (const AvError &e) {
        if (std::getenv("LVE_EXPORT_DEBUG"))
            std::fprintf(stderr, "segment smart: %s\n", e.what());
        g_unlink(tmp.c_str());
        if (std::string(e.what()) == "cancelled")
            r.cancelled = true;
        return false;
    } catch (...) {
        g_unlink(tmp.c_str());
        throw;
    }
    r.frames = long(frames);
    r.smart_copy = true;
    r.partial_smart = true;
    r.audio_copy = audio.copy;
    if (s.audio && (s.loudnorm || s.loudness_target != 0) && r.loudness_before.valid && !r.loudness_after.valid)
        r.loudness_after = measure_project(project, start, end, {},
                                           loudness_filter(r.loudness_before,
                                                           s.loudness_target != 0 ? s.loudness_target : -14.0,
                                                           s.true_peak));
    r.video_codec = want == AV_CODEC_ID_HEVC ? "segment-hevc" : want == AV_CODEC_ID_PRORES ? "segment-prores" : "segment-h264";
    r.width = project.width;
    r.height = project.height;
    r.seconds_of_video = double(end - start) / kSecond;
    if (s.progress && !s.progress(1)) {
        g_unlink(tmp.c_str());
        r.cancelled = true;
        r.smart_copy = false;
        r.partial_smart = false;
        return false;
    }
    return frames > 0;
}

}  // namespace

bool cached_keyframe_at(const std::string &path, Micros t) { return keyframe_at(path, t); }

void clear_source_probe_cache() {
    std::lock_guard<std::mutex> lock(probe_mu);
    probe_cache.clear();
}

namespace {

// Audio-only files must use a codec the container accepts. The preset
// advertises Opus / FLAC / MP3; the CLI only sets the path.
void apply_audio_only_codec(ExportSettings &s) {
    if (s.video)
        return;
    const auto dot = s.path.rfind('.');
    std::string ext = dot == std::string::npos ? "" : s.path.substr(dot + 1);
    for (char &c : ext)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ext == "opus" || ext == "ogg" || ext == "oga")
        s.audio_codec = "libopus";
    else if (ext == "flac")
        s.audio_codec = "flac";
    else if (ext == "mp3")
        s.audio_codec = "libmp3lame";
}

}  // namespace

namespace {

std::string resolved_path(const std::string &path) {
    char buf[PATH_MAX];
    if (realpath(path.c_str(), buf))
        return buf;
    gchar *c = g_canonicalize_filename(path.c_str(), nullptr);
    std::string out = c ? c : path;
    g_free(c);
    return out;
}

bool same_media_file(const std::string &a, const std::string &b) {
    if (a.empty() || b.empty())
        return false;
    struct stat sa {}, sb {};
    const bool a_ok = ::stat(a.c_str(), &sa) == 0;
    const bool b_ok = ::stat(b.c_str(), &sb) == 0;
    if (a_ok && b_ok && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino)
        return true;
    return resolved_path(a) == resolved_path(b);
}

std::string export_overwrites_media(const Project &project, const std::string &target) {
    auto hit = [&](const std::string &media) -> std::string {
        if (media.empty() || is_sequence_path(media))
            return {};
        if (same_media_file(target, media))
            return media;
        return {};
    };
    for (const auto &m : project.media)
        if (std::string h = hit(m.path); !h.empty())
            return h;
    auto scan = [&](const std::vector<Track> &trs) -> std::string {
        for (const Track &t : trs) {
            if (std::string h = hit(t.lut); !h.empty())
                return h;
            for (const Clip &c : t.clips) {
                if (std::string h = hit(c.path); !h.empty())
                    return h;
                if (std::string h = hit(c.grade.lut); !h.empty())
                    return h;
            }
        }
        return {};
    };
    if (std::string h = scan(project.tracks); !h.empty())
        return h;
    for (const Sequence &s : project.sequences)
        if (std::string h = scan(s.tracks); !h.empty())
            return h;
    if (!project.output_lut.empty())
        if (std::string h = hit(project.output_lut); !h.empty())
            return h;
    return {};
}

std::int64_t export_frame_count(const Project &project, const ExportSettings &s) {
    const int fps_num = s.fps_num > 0 ? s.fps_num : project.fps_num;
    const int fps_den = std::max(1, s.fps_num > 0 ? s.fps_den : project.fps_den);
    const Micros end = s.end < 0 ? project.duration() : std::min(s.end, project.duration());
    const Micros start = std::clamp<Micros>(s.start, 0, std::max<Micros>(0, end));
    if (end <= start || fps_num <= 0)
        return 0;
    // Same count the export loop renders, and image sequences number from 1.
    const std::int64_t first = av_rescale(start, fps_num, kSecond * std::int64_t(fps_den));
    const std::int64_t last = av_rescale(end, fps_num, kSecond * std::int64_t(fps_den));
    return std::max<std::int64_t>(1, last - first);
}

struct MediaIdentity {
    std::string path;
    std::string resolved;
    dev_t dev = 0;
    ino_t ino = 0;
    bool have_ino = false;
};

void add_media_identity(std::vector<MediaIdentity> &ids, const std::string &path) {
    if (path.empty() || is_sequence_path(path))
        return;
    for (const MediaIdentity &have : ids)
        if (have.path == path)
            return;
    MediaIdentity id;
    id.path = path;
    id.resolved = resolved_path(path);
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) {
        id.dev = st.st_dev;
        id.ino = st.st_ino;
        id.have_ino = true;
    }
    ids.push_back(std::move(id));
}

std::vector<MediaIdentity> project_media_identities(const Project &project) {
    std::vector<MediaIdentity> ids;
    for (const auto &m : project.media)
        add_media_identity(ids, m.path);
    auto scan = [&](const std::vector<Track> &trs) {
        for (const Track &t : trs) {
            add_media_identity(ids, t.lut);
            for (const Clip &c : t.clips) {
                add_media_identity(ids, c.path);
                add_media_identity(ids, c.grade.lut);
            }
        }
    };
    scan(project.tracks);
    for (const Sequence &s : project.sequences)
        scan(s.tracks);
    add_media_identity(ids, project.output_lut);
    return ids;
}

// A destination can replace media only when that directory entry already
// exists. Missing frame names are created, not overwritten.
std::string existing_media_conflict(const std::vector<MediaIdentity> &ids, const std::string &target) {
    struct stat lst {};
    if (target.empty() || ::lstat(target.c_str(), &lst) != 0)
        return {};
    struct stat st {};
    const bool have_ino = ::stat(target.c_str(), &st) == 0;
    const std::string resolved = resolved_path(target);
    for (const MediaIdentity &m : ids) {
        if (have_ino && m.have_ino && m.dev == st.st_dev && m.ino == st.st_ino)
            return m.path;
        if (!resolved.empty() && resolved == m.resolved)
            return m.path;
    }
    return {};
}

}  // namespace

std::string export_media_conflict(const Project &project, const ExportSettings &settings) {
    ExportSettings adjusted = settings;
    apply_audio_only_codec(adjusted);
    const ExportSettings &s = adjusted;
    const std::vector<MediaIdentity> ids = project_media_identities(project);
    if (std::string hit = existing_media_conflict(ids, s.path); !hit.empty())
        return hit;
    // A path that does not exist yet can still name the same media file.
    if (std::string hit = export_overwrites_media(project, s.path); !hit.empty())
        return hit;
    if (!(s.video && is_sequence_codec(s.video_codec)))
        return {};
    gchar *dir = g_path_get_dirname(s.path.c_str());
    gchar *base = g_path_get_basename(s.path.c_str());
    std::string stem = base;
    g_free(base);
    if (auto dot = stem.rfind('.'); dot != std::string::npos)
        stem = stem.substr(0, dot);
    const std::string wav = std::string(dir) + "/" + stem + ".wav";
    g_free(dir);
    if (s.audio) {
        if (std::string hit = existing_media_conflict(ids, wav); !hit.empty())
            return hit;
        if (std::string hit = export_overwrites_media(project, wav); !hit.empty())
            return hit;
    }
    // These are the names moved from the partial folder into the export folder.
    const std::int64_t frames = export_frame_count(project, s);
    for (std::int64_t i = 1; i <= frames; ++i)
        if (std::string hit = existing_media_conflict(ids, sequence_frame_file(s.path, int(i))); !hit.empty())
            return hit;
    return {};
}

ExportResult export_project(const Project &project, const ExportSettings &settings) {
    ExportSettings adjusted = settings;
    apply_audio_only_codec(adjusted);
    const ExportSettings &s = adjusted;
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
    {
        const std::string conflict = export_media_conflict(project, s);
        if (!conflict.empty()) {
            r.error = "export would overwrite source media used by this project: " + conflict;
            r.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            return r;
        }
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

        const std::string want_lut = !s.lut.empty() ? s.lut : s.lut_from_project ? project.output_lut : std::string();
        if (!want_lut.empty()) {
            std::string lut_error;
            if (!lut_readable(want_lut, &lut_error))
                throw AvError("output LUT cannot be read: " + want_lut +
                              (lut_error.empty() ? std::string() : " (" + lut_error + ")"));
        }

        if (try_smart_copy(project, s, start, end, fps_num, fps_den, tmp, r)) {
            if (g_rename(tmp.c_str(), s.path.c_str()) != 0)
                throw AvError("cannot write " + s.path);
            r.ok = true;
            r.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            r.realtime_factor = r.wall_seconds > 0 ? r.seconds_of_video / r.wall_seconds : 0;
            return r;
        }
        if (r.cancelled) {
            discard();
            return r;
        }
        if (try_segment_smart(project, s, start, end, fps_num, fps_den, tmp, r)) {
            if (g_rename(tmp.c_str(), s.path.c_str()) != 0)
                throw AvError("cannot write " + s.path);
            r.ok = true;
            r.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            r.realtime_factor = r.wall_seconds > 0 ? r.seconds_of_video / r.wall_seconds : 0;
            return r;
        }
        if (r.cancelled) {
            discard();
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
            co.ram_grade = co.depth <= 8 && !(std::getenv("LVE_LUT3D_EXPORT") && std::getenv("LVE_LUT3D_EXPORT")[0] == '1');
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

        // Stabilize: wait for vidstabdetect so the export is fully stabilized.
        if (s.video) {
            std::atomic<bool> stop{false};
            for (const Track &t : project.tracks) {
                if (!t.picture() || t.hidden)
                    continue;
                for (const Clip &c : t.clips) {
                    if (c.kind != ClipKind::Media || c.end() <= start || c.start >= end)
                        continue;
                    const Effect *st = c.effect("stabilize");
                    if (!st || !st->enabled)
                        continue;
                    const bool ok = stabilize_ensure(c, [&](double f) {
                        if (s.progress && !s.progress(std::clamp(f, 0.0, 0.05)))
                            stop = true;
                        return !stop;
                    }, &stop);
                    if (stop) {
                        r.cancelled = true;
                        throw AvError("cancelled");
                    }
                    if (!ok)
                        std::fprintf(stderr, "lunduke-video-editor: stabilize for %s failed (deshake instead)\n",
                                     c.path.c_str());
                }
            }
        }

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
                    flow_request(c, project.fps());
                    const bool ok = flow_ensure(c, project.fps(), [&](double f) {
                        if (s.progress && !s.progress(std::clamp(f, 0.0, 0.20)))
                            stop = true;
                        return !stop;
                    }, &stop);
                    if (stop) {
                        r.cancelled = true;
                        throw AvError("cancelled");
                    }
                    if (!ok)
                        std::fprintf(stderr, "lunduke-video-editor: optical flow for %s: blending instead\n",
                                     c.path.c_str());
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
            std::deque<FramePtr> probed;
            if (automatic) {
                // The encoder and the filters already use every core; a
                // second compositor only pays when each frame takes long to
                // render (heavy effects). Time frames 3..8 (the first ones
                // open the files and build the graphs). Keep frames 0..8 so
                // the export can reuse them instead of rendering twice.
                const std::int64_t probe = std::min<std::int64_t>(count, 9);
                auto t0 = std::chrono::steady_clock::now();
                for (std::int64_t k = 0; k < probe; ++k) {
                    if (!progress(0.0)) {
                        r.cancelled = true;
                        throw AvError("cancelled");
                    }
                    if (k == 3)
                        t0 = std::chrono::steady_clock::now();
                    FramePtr f = comp->render(time_of(k));
                    f->pts = k;
                    probed.push_back(std::move(f));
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
            if (workers <= 1) {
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
                            FramePtr f;
                            if (k < std::int64_t(probed.size()))
                                f = std::move(probed[std::size_t(k)]);
                            else
                                f = comp->render(time_of(k));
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
