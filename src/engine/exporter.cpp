// SPDX-License-Identifier: GPL-3.0-or-later

#include "exporter.hpp"

#include "audio_mixer.hpp"
#include "compositor.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <chrono>
#include <cmath>
#include <cstdio>

namespace lve {

const std::vector<ExportPreset> &export_presets() {
    static const std::vector<ExportPreset> list = {
        {"youtube-1080p", "YouTube 1080p", "H.264 + AAC \u00b7 MP4 \u00b7 1920\u00d71080", "mp4"},
        {"youtube-4k", "YouTube 4K", "H.264 + AAC \u00b7 MP4 \u00b7 3840\u00d72160", "mp4"},
        {"small-720p", "Small / Web 720p", "H.264 + AAC \u00b7 MP4 \u00b7 1280\u00d7720", "mp4"},
        {"open-av1", "Open formats", "AV1 + Opus \u00b7 WebM", "webm"},
        {"archive", "Archive (high quality)", "H.264 CRF 12 + FLAC \u00b7 MKV", "mkv"},
        {"audio-only", "Audio only", "Opus \u00b7 FLAC \u00b7 MP3", "opus"},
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
    } else if (id == "archive") {
        s.crf = 12;
        s.speed = "fast";
        s.audio_codec = "flac";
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
        if (s.video_codec != "libx264")
            mbps *= 0.55;
        bps += mbps * 1e6;
    }
    if (s.audio)
        bps += s.audio_codec == "flac" ? 900000.0 : s.audio_codec.rfind("pcm_", 0) == 0 ? 1536000.0 : s.audio_bitrate;
    return bps * secs / 8.0;
}

void export_working_space(const Project &project, const ExportSettings &s, int &depth, int &chroma) {
    depth = project.precision > 8 ? 10 : 8;
    chroma = 420;
    const AVPixelFormat f = s.pix_fmt.empty() ? AV_PIX_FMT_YUV420P : av_get_pix_fmt(s.pix_fmt.c_str());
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

ExportResult export_project(const Project &project, const ExportSettings &s) {
    const auto t0 = std::chrono::steady_clock::now();
    ExportResult r;
    const std::string tmp = temp_path_for(s.path);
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

        std::unique_ptr<Compositor> comp;
        if (s.video) {
            CompositorOptions co;
            co.scale = s.width > 0 ? double(s.width) / project.width : 1.0;
            co.out_format = s.pix_fmt.empty() ? AV_PIX_FMT_YUV420P : av_get_pix_fmt(s.pix_fmt.c_str());
            if (co.out_format == AV_PIX_FMT_NONE)
                throw AvError("unknown pixel format " + s.pix_fmt);
            export_working_space(project, s, co.depth, co.chroma);
            co.output_lut = !s.lut.empty() ? s.lut : s.lut_from_project ? project.output_lut : std::string();
            co.keep_window = kSecond / 2;  // export only goes forward
            comp = std::make_unique<Compositor>(project, co);
            r.width = comp->width();
            r.height = comp->height();
        }
        WriterOptions wo;
        wo.width = r.width ? r.width : project.width;
        wo.height = r.height ? r.height : project.height;
        wo.fps = AVRational{fps_num, fps_den};
        wo.video = s.video;
        wo.audio = s.audio;
        wo.video_codec = s.video_codec;
        wo.audio_codec = s.audio_codec;
        if (!s.pix_fmt.empty())
            wo.pix_fmt = av_get_pix_fmt(s.pix_fmt.c_str());
        wo.x264_preset = s.speed;
        wo.crf = s.crf;
        wo.gop = std::max(1, int(std::lround(2.0 * fps_num / fps_den)));
        wo.audio_bitrate = s.audio_bitrate;
        g_unlink(tmp.c_str());
        auto writer = std::make_unique<Writer>(tmp, wo);

        std::unique_ptr<AudioMixer> mixer;
        if (s.audio) {
            mixer = std::make_unique<AudioMixer>(project, writer->audio_format(), writer->audio_frame_size(),
                                                 s.loudnorm ? AudioMixer::kLoudnorm : "");
            mixer->seek(start);
        }

        const std::int64_t total_samples = av_rescale(end - start, AudioMixer::kRate, kSecond);
        std::int64_t audio_samples = 0;
        auto feed_audio = [&](std::int64_t need) {
            while (mixer && audio_samples < need && audio_samples < total_samples) {
                FramePtr a = mixer->next();
                a->pts = audio_samples;
                audio_samples += a->nb_samples;
                writer->audio(a.get());
            }
        };

        if (s.video) {
            const std::int64_t first = av_rescale(start, fps_num, kSecond * std::int64_t(fps_den));
            const std::int64_t last = av_rescale(end, fps_num, kSecond * std::int64_t(fps_den));
            const std::int64_t count = std::max<std::int64_t>(1, last - first);
            for (std::int64_t k = 0; k < count; ++k) {
                const Micros t = start + av_rescale(k, kSecond * fps_den, fps_num);
                FramePtr f = comp->render(t);
                f->pts = k;
                writer->video(f.get());
                ++r.frames;
                feed_audio(av_rescale(k + 1, std::int64_t(AudioMixer::kRate) * fps_den, fps_num));
                if (s.progress && !s.progress(double(k + 1) / count)) {
                    r.cancelled = true;
                    break;
                }
            }
            r.graphs_built = comp->graphs_built();
            r.seconds_of_video = double(r.frames) * fps_den / fps_num;
        } else {
            while (audio_samples < total_samples) {
                feed_audio(audio_samples + AudioMixer::kRate / 10);
                if (s.progress && !s.progress(double(audio_samples) / total_samples)) {
                    r.cancelled = true;
                    break;
                }
            }
            r.seconds_of_video = double(audio_samples) / AudioMixer::kRate;
        }
        if (r.cancelled) {
            writer.reset();
            g_unlink(tmp.c_str());
        } else {
            writer->finish();
            writer.reset();
            if (g_rename(tmp.c_str(), s.path.c_str()) != 0)
                throw AvError("cannot write " + s.path);
            r.ok = true;
        }
    } catch (const std::exception &e) {
        r.error = e.what();
        g_unlink(tmp.c_str());
    }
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
