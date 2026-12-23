// SPDX-License-Identifier: GPL-3.0-or-later

#include "writer.hpp"

extern "C" {
#include <libavutil/display.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <mutex>
#include <utility>
#include <vector>

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace lve {

namespace {

int speed_index(const std::string &preset) {
    if (preset == "ultrafast" || preset == "superfast" || preset == "veryfast")
        return 0;
    if (preset == "faster" || preset == "fast" || preset == "medium")
        return 1;
    return 2;  // slow, slower, veryslow
}

AVSampleFormat pick_sample_format(const AVCodecContext *ctx, const AVCodec *codec) {
    const AVSampleFormat *fmts = nullptr;
    int n = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void *configs = nullptr;
    if (avcodec_get_supported_config(ctx, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &configs, &n) < 0 || !configs ||
        n <= 0)
        return AV_SAMPLE_FMT_FLTP;
    fmts = static_cast<const AVSampleFormat *>(configs);
#else
    (void)ctx;
    fmts = codec->sample_fmts;
    if (!fmts)
        return AV_SAMPLE_FMT_FLTP;
    while (fmts[n] != AV_SAMPLE_FMT_NONE)
        ++n;
    if (n <= 0)
        return AV_SAMPLE_FMT_FLTP;
#endif
    for (AVSampleFormat want : {AV_SAMPLE_FMT_FLTP, AV_SAMPLE_FMT_FLT, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_S16,
                                AV_SAMPLE_FMT_S32P, AV_SAMPLE_FMT_S16P})
        for (int i = 0; i < n; ++i)
            if (fmts[i] == want)
                return want;
    return fmts[0];
}

}  // namespace

bool Writer::encoder_available(const std::string &name) { return avcodec_find_encoder_by_name(name.c_str()) != nullptr; }

bool Writer::is_hardware_codec(const std::string &name) {
    return name.find("_vaapi") != std::string::npos || name.find("_nvenc") != std::string::npos;
}

std::string Writer::vaapi_device() {
    if (const char *env = std::getenv("LVE_VAAPI_DEVICE"); env && *env)
        return env;
    return "/dev/dri/renderD128";
}

// Perf round 1 (item 15): the first hardware H.264 encoder that really opens
// here (NVENC, then VA-API), found by encoding one small frame; "" when
// there is none. Checked once. LVE_HW_ENCODE=0 hides them, LVE_HW_ENCODER
// names one. Untested on real GPUs: the box this was written on has none.
std::string Writer::hardware_h264_encoder() {
    static std::once_flag once;
    static std::string found;
    std::call_once(once, [] {
        if (const char *off = std::getenv("LVE_HW_ENCODE"); off && *off == '0')
            return;
        std::vector<std::string> names = {"h264_nvenc", "h264_vaapi"};
        if (const char *env = std::getenv("LVE_HW_ENCODER"); env && *env)
            names = {env};
        for (const auto &n : names) {
            if (!encoder_available(n))
                continue;
            char tmpl[] = "/tmp/lve-hwprobe-XXXXXX";
            if (!g_mkdtemp(tmpl))
                return;
            const std::string path = std::string(tmpl) + "/probe.mp4";
            try {
                WriterOptions o;
                o.width = 256;
                o.height = 144;
                o.audio = false;
                o.video_codec = n;
                Writer wr(path, o);
                FramePtr f = make_frame();
                f->width = 256;
                f->height = 144;
                f->format = AV_PIX_FMT_YUV420P;
                if (av_frame_get_buffer(f.get(), 0) >= 0) {
                    for (int p = 0; p < 3; ++p)
                        for (int y = 0; y < (p ? 72 : 144); ++y)
                            std::memset(f->data[p] + y * f->linesize[p], p ? 128 : 64, p ? 128 : 256);
                    f->pts = 0;
                    wr.video(f.get());
                    wr.finish();
                    found = n;
                }
            } catch (const std::exception &) {
            }
            g_unlink(path.c_str());
            g_rmdir(tmpl);
            if (!found.empty())
                return;
        }
    });
    return found;
}

std::string Writer::hardware_hevc_encoder() {
    static std::once_flag once;
    static std::string found;
    std::call_once(once, [] {
        if (const char *off = std::getenv("LVE_HW_ENCODE"); off && *off == '0')
            return;
        std::vector<std::string> names = {"hevc_nvenc", "hevc_vaapi"};
        if (const char *env = std::getenv("LVE_HW_ENCODER"); env && *env)
            names = {env};
        for (const auto &n : names) {
            if (!encoder_available(n))
                continue;
            char tmpl[] = "/tmp/lve-hwprobe-XXXXXX";
            if (!g_mkdtemp(tmpl))
                return;
            const std::string path = std::string(tmpl) + "/probe.mp4";
            try {
                WriterOptions o;
                o.width = 256;
                o.height = 144;
                o.audio = false;
                o.video_codec = n;
                o.pix_fmt = n.find("vaapi") != std::string::npos ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
                Writer wr(path, o);
                FramePtr f = make_frame();
                f->width = 256;
                f->height = 144;
                f->format = o.pix_fmt;
                if (av_frame_get_buffer(f.get(), 0) >= 0) {
                    f->pts = 0;
                    wr.video(f.get());
                    wr.finish();
                    found = n;
                }
            } catch (const std::exception &) {
            }
            g_unlink(path.c_str());
            g_rmdir(tmpl);
            if (!found.empty())
                return;
        }
    });
    return found;
}

// A constructor that throws never runs the destructor: free what was
// opened so far, then rethrow (review-1 B4: an export into a missing folder
// leaked the opened encoders, x264 threads included).
Writer::Writer(const std::string &path, const WriterOptions &o) {
    try {
        open(path, o);
    } catch (...) {
        release();
        throw;
    }
}

void Writer::release() {
    avcodec_free_context(&venc_);
    av_buffer_unref(&hw_frames_);
    av_buffer_unref(&hw_device_);
    sws_freeContext(hw_sws_);
    hw_sws_ = nullptr;
    nv12_.reset();
    avcodec_free_context(&aenc_);
    avcodec_free_context(&senc_);
    if (fmt_) {
        for (unsigned i = 0; i < fmt_->nb_chapters; ++i) {
            if (fmt_->chapters[i])
                av_dict_free(&fmt_->chapters[i]->metadata);
            av_free(fmt_->chapters[i]);
        }
        av_freep(&fmt_->chapters);
        fmt_->nb_chapters = 0;
    }
    if (fmt_ && !(fmt_->oformat->flags & AVFMT_NOFILE))
        avio_closep(&fmt_->pb);
    avformat_free_context(fmt_);
    fmt_ = nullptr;
    av_packet_free(&pkt_);
}

void Writer::open(const std::string &path, const WriterOptions &o) {
    check(avformat_alloc_output_context2(&fmt_, nullptr, nullptr, path.c_str()), "output " + path);
    pkt_ = av_packet_alloc();
    int threads = o.threads;
    if (const char *env = std::getenv("LVE_X264_THREADS"))
        threads = std::atoi(env);
    // Round 4: 0 meant "FFmpeg decides", which opened 6 x264 threads on a
    // 4-core box. Cap at the hardware thread count.
    if (threads <= 0)
        threads = int(std::max(1u, std::thread::hardware_concurrency()));
    if (o.video) {
        const AVCodec *codec = avcodec_find_encoder_by_name(o.video_codec.c_str());
        if (!codec)
            throw AvError("the " + o.video_codec + " encoder is not available");
        venc_ = avcodec_alloc_context3(codec);
        venc_->width = o.width;
        venc_->height = o.height;
        venc_->pix_fmt = o.pix_fmt;
        if (o.video_codec.find("_vaapi") != std::string::npos) {
            // Item 15: VA-API takes NV12 surfaces; frames are converted and
            // uploaded in video().
            check(av_hwdevice_ctx_create(&hw_device_, AV_HWDEVICE_TYPE_VAAPI, vaapi_device().c_str(), nullptr, 0),
                  "open the VA-API device " + vaapi_device());
            hw_frames_ = av_hwframe_ctx_alloc(hw_device_);
            if (!hw_frames_)
                throw AvError("VA-API frames");
            auto *fc = reinterpret_cast<AVHWFramesContext *>(hw_frames_->data);
            fc->format = AV_PIX_FMT_VAAPI;
            fc->sw_format = AV_PIX_FMT_NV12;
            fc->width = o.width;
            fc->height = o.height;
            fc->initial_pool_size = 20;
            check(av_hwframe_ctx_init(hw_frames_), "VA-API frame pool");
            venc_->pix_fmt = AV_PIX_FMT_VAAPI;
            venc_->hw_frames_ctx = av_buffer_ref(hw_frames_);
        }
        venc_->time_base = av_inv_q(o.fps);
        venc_->framerate = o.fps;
        venc_->gop_size = o.gop;
        venc_->sample_aspect_ratio = AVRational{1, 1};
        venc_->color_range = o.colour.range;
        venc_->colorspace = o.colour.matrix;
        venc_->color_primaries = o.colour.primaries;
        venc_->color_trc = o.colour.trc;
        venc_->thread_count = threads;
        if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
            venc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        const int speed = speed_index(o.x264_preset);
        if (o.video_codec == "libx264") {
            av_opt_set(venc_->priv_data, "preset", o.x264_preset.c_str(), 0);
            av_opt_set_int(venc_->priv_data, "crf", o.crf, 0);
            if (o.gop == 1)
                av_opt_set(venc_->priv_data, "x264-params", "keyint=1", 0);
        } else if (o.video_codec.find("_nvenc") != std::string::npos) {
            // Item 15: constant quality near x264's CRF.
            av_opt_set(venc_->priv_data, "preset", speed_index(o.x264_preset) == 2 ? "p6" : speed_index(o.x264_preset) == 1 ? "p5" : "p4", 0);
            av_opt_set(venc_->priv_data, "rc", "vbr", 0);
            av_opt_set_int(venc_->priv_data, "cq", o.crf, 0);
            venc_->bit_rate = 0;
        } else if (o.video_codec.find("_vaapi") != std::string::npos) {
            av_opt_set(venc_->priv_data, "rc_mode", "CQP", 0);
            venc_->global_quality = o.crf;
            venc_->max_b_frames = 0;
        } else if (o.video_codec == "libx265") {
            av_opt_set(venc_->priv_data, "preset", o.x264_preset.c_str(), 0);
            av_opt_set_int(venc_->priv_data, "crf", o.crf, 0);
            av_opt_set(venc_->priv_data, "x265-params", o.gop == 1 ? "log-level=error:keyint=1" : "log-level=error", 0);
            // Apple players want hvc1 in MP4 / MOV.
            venc_->codec_tag = MKTAG('h', 'v', 'c', '1');
        } else if (o.video_codec == "prores_ks") {
            av_opt_set(venc_->priv_data, "profile", o.profile.empty() ? "hq" : o.profile.c_str(), 0);
            av_opt_set(venc_->priv_data, "vendor", "apl0", 0);
        } else if (o.video_codec == "dnxhd") {
            av_opt_set(venc_->priv_data, "profile", o.profile.empty() ? "dnxhr_hq" : o.profile.c_str(), 0);
        } else if (o.video_codec == "ffv1") {
            // Version 3: per-slice CRCs, multithreaded slices, all intra.
            av_opt_set_int(venc_->priv_data, "level", 3, 0);
            av_opt_set_int(venc_->priv_data, "slicecrc", 1, 0);
            av_opt_set_int(venc_->priv_data, "slices", 16, 0);
            av_opt_set_int(venc_->priv_data, "coder", 1, 0);
            venc_->gop_size = 1;
        } else if (o.video_codec == "libvpx-vp9") {
            venc_->bit_rate = 0;
            av_opt_set_int(venc_->priv_data, "crf", o.crf, 0);
            av_opt_set(venc_->priv_data, "deadline", "good", 0);
            av_opt_set_int(venc_->priv_data, "cpu-used", speed == 0 ? 5 : speed == 1 ? 3 : 1, 0);
            av_opt_set_int(venc_->priv_data, "row-mt", 1, 0);
        } else if (o.video_codec == "libsvtav1") {
            av_opt_set_int(venc_->priv_data, "crf", o.crf, 0);
            av_opt_set_int(venc_->priv_data, "preset", speed == 0 ? 10 : speed == 1 ? 8 : 6, 0);
        } else if (o.video_codec == "libaom-av1") {
            av_opt_set_int(venc_->priv_data, "crf", o.crf, 0);
            av_opt_set_int(venc_->priv_data, "cpu-used", speed == 0 ? 8 : speed == 1 ? 6 : 4, 0);
            av_opt_set_int(venc_->priv_data, "row-mt", 1, 0);
            av_opt_set(venc_->priv_data, "usage", "realtime", 0);
        }
        check(avcodec_open2(venc_, codec, nullptr), "open " + o.video_codec);
        vst_ = avformat_new_stream(fmt_, nullptr);
        avcodec_parameters_from_context(vst_->codecpar, venc_);
        if (o.rotation % 360) {
            AVPacketSideData *sd = av_packet_side_data_new(&vst_->codecpar->coded_side_data,
                                                           &vst_->codecpar->nb_coded_side_data,
                                                           AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(int32_t), 0);
            if (sd)
                av_display_rotation_set(reinterpret_cast<int32_t *>(sd->data), double(o.rotation));  // clockwise
        }
        vst_->time_base = venc_->time_base;
        vst_->avg_frame_rate = o.fps;
    }
    if (o.audio) {
        const AVCodec *codec = avcodec_find_encoder_by_name(o.audio_codec.c_str());
        if (!codec)
            throw AvError("the " + o.audio_codec + " encoder is not available");
        aenc_ = avcodec_alloc_context3(codec);
        aenc_->sample_rate = 48000;
        aenc_->sample_fmt = pick_sample_format(aenc_, codec);
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&aenc_->ch_layout, &stereo);
        if (o.audio_codec != "flac" && o.audio_codec.rfind("pcm_", 0) != 0)
            aenc_->bit_rate = o.audio_bitrate;
        aenc_->time_base = AVRational{1, 48000};
        if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
            aenc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        check(avcodec_open2(aenc_, codec, nullptr), "open " + o.audio_codec);
        ast_ = avformat_new_stream(fmt_, nullptr);
        avcodec_parameters_from_context(ast_->codecpar, aenc_);
        ast_->time_base = aenc_->time_base;
    }
    pending_subs_ = o.subtitles;
    if (!o.subtitle_codec.empty() && !o.subtitles.empty()) {
        const AVCodec *codec = avcodec_find_encoder_by_name(o.subtitle_codec.c_str());
        if (!codec && o.subtitle_codec == "srt")
            codec = avcodec_find_encoder(AV_CODEC_ID_SUBRIP);
        if (!codec && o.subtitle_codec == "webvtt")
            codec = avcodec_find_encoder(AV_CODEC_ID_WEBVTT);
        if (!codec && o.subtitle_codec == "mov_text")
            codec = avcodec_find_encoder(AV_CODEC_ID_MOV_TEXT);
        if (codec) {
            senc_ = avcodec_alloc_context3(codec);
            senc_->time_base = AVRational{1, 1000};
            senc_->width = o.width;
            senc_->height = o.height;
            // mov_text / srt / webvtt encoders refuse to open without an ASS header.
            static const char kAss[] =
                "[Script Info]\nScriptType: v4.00+\n\n[V4+ Styles]\n"
                "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
                "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
                "Alignment, MarginL, MarginR, MarginV, Encoding\n"
                "Style: Default,Sans,16,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n\n"
                "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
            senc_->subtitle_header = static_cast<uint8_t *>(av_malloc(sizeof kAss));
            if (senc_->subtitle_header) {
                std::memcpy(senc_->subtitle_header, kAss, sizeof kAss);
                senc_->subtitle_header_size = int(sizeof kAss - 1);
            }
            if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
                senc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            if (avcodec_open2(senc_, codec, nullptr) >= 0) {
                sst_ = avformat_new_stream(fmt_, nullptr);
                avcodec_parameters_from_context(sst_->codecpar, senc_);
                sst_->time_base = senc_->time_base;
            } else {
                avcodec_free_context(&senc_);
            }
        }
    }
    write_chapters(o);
    if (!(fmt_->oformat->flags & AVFMT_NOFILE))
        check(avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE), "write " + path);
    AVDictionary *opts = nullptr;
    const std::string mux = fmt_->oformat->name;
    if (mux == "mp4" || mux == "mov" || mux == "ipod")
        av_dict_set(&opts, "movflags", "+faststart", 0);
    const int ret = avformat_write_header(fmt_, &opts);
    av_dict_free(&opts);
    check(ret, "write header");
    header_ = true;
}

Writer::~Writer() {
    if (!finished_ && header_) {
        try {
            finish();
        } catch (...) {
        }
    }
    release();
}

int Writer::audio_frame_size() const {
    if (!aenc_ || aenc_->frame_size <= 0)
        return 1024;
    return aenc_->frame_size;
}

void Writer::drain(AVCodecContext *enc, AVStream *st) {
    for (;;) {
        int ret = avcodec_receive_packet(enc, pkt_);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return;
        check(ret, "encode");
        av_packet_rescale_ts(pkt_, enc->time_base, st->time_base);
        pkt_->stream_index = st->index;
        check(av_interleaved_write_frame(fmt_, pkt_), "mux");
    }
}

void Writer::video(AVFrame *frame) {
    if (!venc_)
        return;
    frame->pict_type = AV_PICTURE_TYPE_NONE;
        if (hw_frames_) {
        // Item 15 / round 2: upload NV12 (already NV12 when the compositor
        // wrote that format) to a VA-API surface.
        const AVFrame *src = frame;
        if (frame->format != AV_PIX_FMT_NV12) {
            if (!nv12_) {
                nv12_ = make_frame();
                nv12_->width = frame->width;
                nv12_->height = frame->height;
                nv12_->format = AV_PIX_FMT_NV12;
                check(av_frame_get_buffer(nv12_.get(), 0), "NV12 frame");
            }
            check(av_frame_make_writable(nv12_.get()), "NV12 writable");
            hw_sws_ = sws_getCachedContext(hw_sws_, frame->width, frame->height, AVPixelFormat(frame->format),
                                           frame->width, frame->height, AV_PIX_FMT_NV12, SWS_POINT, nullptr, nullptr,
                                           nullptr);
            sws_scale(hw_sws_, frame->data, frame->linesize, 0, frame->height, nv12_->data, nv12_->linesize);
            src = nv12_.get();
        }
        FramePtr hw = make_frame();
        check(av_hwframe_get_buffer(hw_frames_, hw.get(), 0), "VA-API surface");
        check(av_hwframe_transfer_data(hw.get(), src, 0), "upload to VA-API");
        hw->pts = frame->pts;
        av_frame_copy_props(hw.get(), frame);
        check(avcodec_send_frame(venc_, hw.get()), "send video");
        drain(venc_, vst_);
        return;
    }
    check(avcodec_send_frame(venc_, frame), "send video");
    drain(venc_, vst_);
}

void Writer::audio(AVFrame *frame) {
    if (!aenc_)
        return;
    check(avcodec_send_frame(aenc_, frame), "send audio");
    drain(aenc_, ast_);
}

void Writer::write_chapters(const WriterOptions &o) {
    if (!fmt_ || o.chapters.empty())
        return;
    const Micros origin = o.chapter_origin;
    const Micros end = o.chapter_end >= 0 ? o.chapter_end : (o.chapters.back().time + kSecond);
    std::vector<Marker> marks;
    for (const Marker &m : o.chapters) {
        if (m.time + 1000 < origin)
            continue;
        if (end >= 0 && m.time >= end)
            continue;
        marks.push_back(m);
    }
    std::sort(marks.begin(), marks.end(), [](const Marker &a, const Marker &b) { return a.time < b.time; });
    marks.erase(std::unique(marks.begin(), marks.end(),
                            [](const Marker &a, const Marker &b) { return a.time == b.time; }),
                marks.end());
    if (marks.empty())
        return;
    // FFmpeg's MP4/MOV chapter track forces a chapter at 0 (trac #7169).
    // When the first marker is later, write a titled lead so players do not
    // show a blank chapter; marker starts stay at their own times.
    const std::string mux = fmt_->oformat ? fmt_->oformat->name : "";
    const bool mp4 = mux == "mp4" || mux == "mov" || mux == "ipod" || mux == "m4v";
    const Micros first = std::max<Micros>(0, marks.front().time - origin);
    const bool lead = mp4 && first > 1000;
    const unsigned n = unsigned(marks.size() + (lead ? 1 : 0));
    fmt_->nb_chapters = n;
    fmt_->chapters = static_cast<AVChapter **>(av_mallocz(sizeof(AVChapter *) * n));
    if (!fmt_->chapters) {
        fmt_->nb_chapters = 0;
        return;
    }
    unsigned out_i = 0;
    if (lead) {
        AVChapter *ch = static_cast<AVChapter *>(av_mallocz(sizeof(AVChapter)));
        fmt_->chapters[out_i] = ch;
        if (ch) {
            ch->id = int(out_i);
            ch->time_base = AVRational{1, 1000000};
            ch->start = 0;
            ch->end = first;
            av_dict_set(&ch->metadata, "title", "Start", 0);
        }
        ++out_i;
    }
    for (std::size_t i = 0; i < marks.size(); ++i, ++out_i) {
        AVChapter *ch = static_cast<AVChapter *>(av_mallocz(sizeof(AVChapter)));
        fmt_->chapters[out_i] = ch;
        if (!ch)
            continue;
        ch->id = int(out_i);
        ch->time_base = AVRational{1, 1000000};
        ch->start = std::max<Micros>(0, marks[i].time - origin);
        const Micros next = i + 1 < marks.size() ? marks[i + 1].time : end;
        ch->end = std::max(ch->start + 1, next - origin);
        const std::string title = marks[i].name.empty() ? "Chapter " + std::to_string(i + 1) : marks[i].name;
        av_dict_set(&ch->metadata, "title", title.c_str(), 0);
    }
}

void Writer::write_subtitles() {
    if (!senc_ || !sst_ || pending_subs_.empty())
        return;
    std::vector<std::uint8_t> buf(1 << 16);
    for (const Cue &c : pending_subs_) {
        const Micros start = c.start;  // already shifted by the exporter
        const Micros end = std::max(c.end, start + 1);
        std::string ass = "0,0,Default,,0,0,0,,";
        for (std::size_t i = 0; i < c.text.size(); ++i) {
            const char ch = c.text[i];
            if (ch == '\n') {
                ass += "\\N";
            } else if (ch == '{') {
                ass += "\\{";
            } else if (ch == '}') {
                ass += "\\}";
            } else if (ch == '\\') {
                // ASS cannot escape a backslash with another backslash:
                // ff_ass_split_override_codes still sees the second '\' of
                // "\\N" as the start of a hard line break. A word-joiner
                // (U+2060) after the backslash breaks \N / \n / \h without
                // changing the visible text (same trick as FFmpeg's ass.c).
                ass += '\\';
                const unsigned char n1 = i + 1 < c.text.size() ? static_cast<unsigned char>(c.text[i + 1]) : 0;
                const unsigned char n2 = i + 2 < c.text.size() ? static_cast<unsigned char>(c.text[i + 2]) : 0;
                const unsigned char n3 = i + 3 < c.text.size() ? static_cast<unsigned char>(c.text[i + 3]) : 0;
                const bool already = n1 == 0xe2 && n2 == 0x81 && n3 == 0xa0;
                if (!already)
                    ass += "\xe2\x81\xa0";
            } else {
                ass += ch;
            }
        }
        AVSubtitleRect rect{};
        rect.type = SUBTITLE_ASS;
        rect.ass = av_strdup(ass.c_str());
        AVSubtitleRect *rects[1] = {&rect};
        AVSubtitle sub{};
        sub.format = 0;
        sub.start_display_time = 0;
        sub.end_display_time = unsigned(std::max<Micros>(1, (end - start) / 1000));
        sub.pts = start / 1000;
        sub.num_rects = 1;
        sub.rects = rects;
        int n = avcodec_encode_subtitle(senc_, buf.data(), int(buf.size()), &sub);
        av_free(rect.ass);
        rect.ass = nullptr;
        if (n <= 0)
            continue;
        AVPacket *pkt = av_packet_alloc();
        av_new_packet(pkt, n);
        std::memcpy(pkt->data, buf.data(), std::size_t(n));
        pkt->pts = start / 1000;
        pkt->dts = pkt->pts;
        pkt->duration = std::max<std::int64_t>(1, (end - start) / 1000);
        pkt->stream_index = sst_->index;
        av_packet_rescale_ts(pkt, AVRational{1, 1000}, sst_->time_base);
        av_interleaved_write_frame(fmt_, pkt);
        av_packet_free(&pkt);
    }
}

void Writer::finish() {
    if (finished_)
        return;
    finished_ = true;
    if (venc_) {
        avcodec_send_frame(venc_, nullptr);
        drain(venc_, vst_);
    }
    if (aenc_) {
        avcodec_send_frame(aenc_, nullptr);
        drain(aenc_, ast_);
    }
    write_subtitles();
    check(av_write_trailer(fmt_), "trailer");
}

namespace {

bool looks_annexb(const AVPacket *pkt) {
    if (!pkt || pkt->size < 4)
        return false;
    const uint8_t *d = pkt->data;
    return d[0] == 0 && d[1] == 0 && (d[2] == 1 || (d[2] == 0 && d[3] == 1));
}

void append_avcc_nal(std::vector<uint8_t> &out, const uint8_t *nal, int n) {
    if (n <= 0)
        return;
    out.push_back(uint8_t((n >> 24) & 0xff));
    out.push_back(uint8_t((n >> 16) & 0xff));
    out.push_back(uint8_t((n >> 8) & 0xff));
    out.push_back(uint8_t(n & 0xff));
    out.insert(out.end(), nal, nal + n);
}

void annexb_param_nals(const uint8_t *d, int sz, AVCodecID id, std::vector<std::pair<const uint8_t *, int>> &nals) {
    int i = 0;
    auto start_at = [&](int p) {
        if (p + 3 <= sz && d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 1)
            return 3;
        if (p + 4 <= sz && d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 0 && d[p + 3] == 1)
            return 4;
        return 0;
    };
    while (i < sz) {
        const int sc = start_at(i);
        if (!sc) {
            ++i;
            continue;
        }
        const int nal0 = i + sc;
        int j = nal0;
        while (j < sz && !start_at(j))
            ++j;
        if (j > nal0) {
            const int nal = id == AV_CODEC_ID_HEVC ? ((d[nal0] >> 1) & 0x3f) : (d[nal0] & 0x1f);
            const bool want = id == AV_CODEC_ID_HEVC ? (nal == 32 || nal == 33 || nal == 34) : (nal == 7 || nal == 8);
            if (want)
                nals.push_back({d + nal0, j - nal0});
        }
        i = j;
    }
}

bool h264_param_nals(const AVCodecParameters *par, std::vector<std::pair<const uint8_t *, int>> &nals) {
    if (!par || !par->extradata || par->extradata_size < 4)
        return false;
    const uint8_t *d = par->extradata;
    const int sz = par->extradata_size;
    if (d[0] != 1) {
        annexb_param_nals(d, sz, AV_CODEC_ID_H264, nals);
        return !nals.empty();
    }
    int i = 5;
    const int nsps = d[i++] & 0x1f;
    for (int s = 0; s < nsps; ++s) {
        if (i + 2 > sz)
            return false;
        const int n = (d[i] << 8) | d[i + 1];
        i += 2;
        if (n <= 0 || i + n > sz)
            return false;
        nals.push_back({d + i, n});
        i += n;
    }
    if (i >= sz)
        return false;
    const int npps = d[i++];
    for (int s = 0; s < npps; ++s) {
        if (i + 2 > sz)
            return false;
        const int n = (d[i] << 8) | d[i + 1];
        i += 2;
        if (n <= 0 || i + n > sz)
            return false;
        nals.push_back({d + i, n});
        i += n;
    }
    return !nals.empty();
}

bool hevc_param_nals(const AVCodecParameters *par, std::vector<std::pair<const uint8_t *, int>> &nals) {
    if (!par || !par->extradata || par->extradata_size < 23)
        return false;
    const uint8_t *d = par->extradata;
    const int sz = par->extradata_size;
    if (d[0] != 1) {
        annexb_param_nals(d, sz, AV_CODEC_ID_HEVC, nals);
        return !nals.empty();
    }
    int i = 22;
    if (i >= sz)
        return false;
    const int narr = d[i++];
    for (int a = 0; a < narr; ++a) {
        if (i + 3 > sz)
            return false;
        i += 1;  // completeness + nal type
        const int nn = (d[i] << 8) | d[i + 1];
        i += 2;
        for (int s = 0; s < nn; ++s) {
            if (i + 2 > sz)
                return false;
            const int n = (d[i] << 8) | d[i + 1];
            i += 2;
            if (n <= 0 || i + n > sz)
                return false;
            nals.push_back({d + i, n});
            i += n;
        }
    }
    return !nals.empty();
}

bool packet_has_param_nal(const AVPacket *pkt, AVCodecID id) {
    if (!pkt || pkt->size < 5)
        return false;
    const uint8_t *d = pkt->data;
    int i = 0;
    while (i + 4 <= pkt->size) {
        const int n = (d[i] << 24) | (d[i + 1] << 16) | (d[i + 2] << 8) | d[i + 3];
        i += 4;
        if (n <= 0 || i + n > pkt->size)
            break;
        const int nal = id == AV_CODEC_ID_HEVC ? ((d[i] >> 1) & 0x3f) : (d[i] & 0x1f);
        if (id == AV_CODEC_ID_H264 && (nal == 7 || nal == 8))
            return true;
        if (id == AV_CODEC_ID_HEVC && (nal == 32 || nal == 33 || nal == 34))
            return true;
        i += n;
    }
    return false;
}

}  // namespace

bool packet_to_avcc(AVPacket *pkt, AVCodecID id) {
    if (!pkt || pkt->size <= 0)
        return false;
    // ProRes (and other non-NAL codecs) can start with 00 00 01 when the
    // frame is a few hundred bytes; treating that as Annex B corrupts it.
    if (id != AV_CODEC_ID_NONE && id != AV_CODEC_ID_H264 && id != AV_CODEC_ID_HEVC)
        return true;
    if (!looks_annexb(pkt))
        return true;
    std::vector<uint8_t> out;
    const uint8_t *d = pkt->data;
    const int sz = pkt->size;
    int i = 0;
    auto start_at = [&](int p) {
        if (p + 3 <= sz && d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 1)
            return 3;
        if (p + 4 <= sz && d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 0 && d[p + 3] == 1)
            return 4;
        return 0;
    };
    while (i < sz) {
        int sc = start_at(i);
        if (!sc) {
            ++i;
            continue;
        }
        const int nal0 = i + sc;
        int j = nal0;
        while (j < sz && !start_at(j))
            ++j;
        append_avcc_nal(out, d + nal0, j - nal0);
        i = j;
    }
    if (out.empty())
        return false;
    if (av_grow_packet(pkt, int(out.size()) - pkt->size) < 0 && int(out.size()) > pkt->size)
        return false;
    if (int(out.size()) < pkt->size)
        av_shrink_packet(pkt, int(out.size()));
    std::memcpy(pkt->data, out.data(), out.size());
    return true;
}

bool prepend_codec_params(AVPacket *pkt, const AVCodecParameters *par) {
    if (!pkt || !par)
        return false;
    if (!packet_to_avcc(pkt, par->codec_id))
        return false;
    if (packet_has_param_nal(pkt, par->codec_id))
        return true;
    std::vector<std::pair<const uint8_t *, int>> nals;
    if (par->codec_id == AV_CODEC_ID_H264) {
        if (!h264_param_nals(par, nals))
            return par->extradata_size <= 0;
    } else if (par->codec_id == AV_CODEC_ID_HEVC) {
        if (!hevc_param_nals(par, nals))
            return par->extradata_size <= 0;
    } else {
        return true;
    }
    std::vector<uint8_t> out;
    for (const auto &n : nals)
        append_avcc_nal(out, n.first, n.second);
    out.insert(out.end(), pkt->data, pkt->data + pkt->size);
    if (av_grow_packet(pkt, int(out.size()) - pkt->size) < 0)
        return false;
    std::memcpy(pkt->data, out.data(), out.size());
    return true;
}

CopyMuxer::CopyMuxer(const std::string &path, const CopyMuxOptions &o) {
    try {
        open(path, o);
    } catch (...) {
        release();
        throw;
    }
}

CopyMuxer::~CopyMuxer() {
    if (!finished_ && header_) {
        try {
            finish();
        } catch (...) {
        }
    }
    release();
}

void CopyMuxer::release() {
    avcodec_free_context(&aenc_);
    avcodec_free_context(&senc_);
    if (fmt_) {
        for (unsigned i = 0; i < fmt_->nb_chapters; ++i) {
            if (fmt_->chapters[i])
                av_dict_free(&fmt_->chapters[i]->metadata);
            av_free(fmt_->chapters[i]);
        }
        av_freep(&fmt_->chapters);
        fmt_->nb_chapters = 0;
    }
    if (fmt_ && !(fmt_->oformat->flags & AVFMT_NOFILE))
        avio_closep(&fmt_->pb);
    avformat_free_context(fmt_);
    fmt_ = nullptr;
    av_packet_free(&pkt_);
}

void CopyMuxer::open(const std::string &path, const CopyMuxOptions &o) {
    if (!o.video)
        throw AvError("smart copy: no video parameters");
    check(avformat_alloc_output_context2(&fmt_, nullptr, nullptr, path.c_str()), "output " + path);
    pkt_ = av_packet_alloc();
    vst_ = avformat_new_stream(fmt_, nullptr);
    check(avcodec_parameters_copy(vst_->codecpar, o.video), "smart copy video params");
    vst_->codecpar->codec_tag = 0;
    if (o.video->codec_id == AV_CODEC_ID_HEVC)
        vst_->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    // Keep the source FourCC so a Standard ProRes copy is not tagged as HQ.
    if (o.video->codec_id == AV_CODEC_ID_PRORES && o.video->codec_tag)
        vst_->codecpar->codec_tag = o.video->codec_tag;
    vst_->time_base = o.video_tb.num > 0 ? o.video_tb : AVRational{1, 90000};
    vst_->avg_frame_rate = o.fps;
    if (o.audio_copy) {
        ast_ = avformat_new_stream(fmt_, nullptr);
        check(avcodec_parameters_copy(ast_->codecpar, o.audio_copy), "smart copy audio params");
        ast_->codecpar->codec_tag = 0;
        ast_->time_base = o.audio_copy_tb.num > 0 ? o.audio_copy_tb : AVRational{1, o.audio_copy->sample_rate};
    } else if (o.encode_audio) {
        const AVCodec *codec = avcodec_find_encoder_by_name(o.audio_codec.c_str());
        if (!codec)
            throw AvError("the " + o.audio_codec + " encoder is not available");
        aenc_ = avcodec_alloc_context3(codec);
        aenc_->sample_rate = 48000;
        aenc_->sample_fmt = pick_sample_format(aenc_, codec);
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&aenc_->ch_layout, &stereo);
        if (o.audio_codec != "flac" && o.audio_codec.rfind("pcm_", 0) != 0)
            aenc_->bit_rate = o.audio_bitrate;
        aenc_->time_base = AVRational{1, 48000};
        if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
            aenc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        check(avcodec_open2(aenc_, codec, nullptr), "open " + o.audio_codec);
        ast_ = avformat_new_stream(fmt_, nullptr);
        avcodec_parameters_from_context(ast_->codecpar, aenc_);
        ast_->time_base = aenc_->time_base;
    }
    pending_subs_ = o.subtitles;
    if (!o.subtitle_codec.empty() && !o.subtitles.empty()) {
        const AVCodec *codec = avcodec_find_encoder_by_name(o.subtitle_codec.c_str());
        if (!codec && o.subtitle_codec == "srt")
            codec = avcodec_find_encoder(AV_CODEC_ID_SUBRIP);
        if (!codec && o.subtitle_codec == "webvtt")
            codec = avcodec_find_encoder(AV_CODEC_ID_WEBVTT);
        if (!codec && o.subtitle_codec == "mov_text")
            codec = avcodec_find_encoder(AV_CODEC_ID_MOV_TEXT);
        if (codec) {
            senc_ = avcodec_alloc_context3(codec);
            senc_->time_base = AVRational{1, 1000};
            senc_->width = o.video->width;
            senc_->height = o.video->height;
            static const char kAss[] =
                "[Script Info]\nScriptType: v4.00+\n\n[V4+ Styles]\n"
                "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
                "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
                "Alignment, MarginL, MarginR, MarginV, Encoding\n"
                "Style: Default,Sans,16,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n\n"
                "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
            senc_->subtitle_header = static_cast<uint8_t *>(av_malloc(sizeof kAss));
            if (senc_->subtitle_header) {
                std::memcpy(senc_->subtitle_header, kAss, sizeof kAss);
                senc_->subtitle_header_size = int(sizeof kAss - 1);
            }
            if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
                senc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            if (avcodec_open2(senc_, codec, nullptr) >= 0) {
                sst_ = avformat_new_stream(fmt_, nullptr);
                avcodec_parameters_from_context(sst_->codecpar, senc_);
                sst_->time_base = senc_->time_base;
            } else {
                avcodec_free_context(&senc_);
            }
        }
    }
    write_chapters(o);
    if (!(fmt_->oformat->flags & AVFMT_NOFILE))
        check(avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE), "write " + path);
    AVDictionary *opts = nullptr;
    const std::string mux = fmt_->oformat->name;
    if (mux == "mp4" || mux == "mov" || mux == "ipod")
        av_dict_set(&opts, "movflags", "+faststart", 0);
    const int ret = avformat_write_header(fmt_, &opts);
    av_dict_free(&opts);
    check(ret, "write header");
    header_ = true;
}

void CopyMuxer::write_chapters(const CopyMuxOptions &o) {
    if (!fmt_ || o.chapters.empty())
        return;
    const Micros origin = o.chapter_origin;
    const Micros end = o.chapter_end >= 0 ? o.chapter_end : (o.chapters.back().time + kSecond);
    std::vector<Marker> marks;
    for (const Marker &m : o.chapters) {
        if (m.time + 1000 < origin)
            continue;
        if (end >= 0 && m.time >= end)
            continue;
        marks.push_back(m);
    }
    std::sort(marks.begin(), marks.end(), [](const Marker &a, const Marker &b) { return a.time < b.time; });
    marks.erase(std::unique(marks.begin(), marks.end(), [](const Marker &a, const Marker &b) { return a.time == b.time; }),
                marks.end());
    if (marks.empty())
        return;
    const std::string mux = fmt_->oformat ? fmt_->oformat->name : "";
    const bool mp4 = mux == "mp4" || mux == "mov" || mux == "ipod" || mux == "m4v";
    const Micros first = std::max<Micros>(0, marks.front().time - origin);
    const bool lead = mp4 && first > 1000;
    const unsigned n = unsigned(marks.size() + (lead ? 1 : 0));
    fmt_->nb_chapters = n;
    fmt_->chapters = static_cast<AVChapter **>(av_mallocz(sizeof(AVChapter *) * n));
    if (!fmt_->chapters) {
        fmt_->nb_chapters = 0;
        return;
    }
    unsigned out_i = 0;
    if (lead) {
        AVChapter *ch = static_cast<AVChapter *>(av_mallocz(sizeof(AVChapter)));
        fmt_->chapters[out_i] = ch;
        if (ch) {
            ch->id = int(out_i);
            ch->time_base = AVRational{1, 1000000};
            ch->start = 0;
            ch->end = first;
            av_dict_set(&ch->metadata, "title", "Start", 0);
        }
        ++out_i;
    }
    for (std::size_t i = 0; i < marks.size(); ++i, ++out_i) {
        AVChapter *ch = static_cast<AVChapter *>(av_mallocz(sizeof(AVChapter)));
        fmt_->chapters[out_i] = ch;
        if (!ch)
            continue;
        ch->id = int(out_i);
        ch->time_base = AVRational{1, 1000000};
        ch->start = std::max<Micros>(0, marks[i].time - origin);
        const Micros next = i + 1 < marks.size() ? marks[i + 1].time : end;
        ch->end = std::max(ch->start + 1, next - origin);
        const std::string title = marks[i].name.empty() ? "Chapter " + std::to_string(i + 1) : marks[i].name;
        av_dict_set(&ch->metadata, "title", title.c_str(), 0);
    }
}

void CopyMuxer::write_subtitles() {
    if (!senc_ || !sst_ || pending_subs_.empty())
        return;
    std::vector<std::uint8_t> buf(1 << 16);
    for (const Cue &c : pending_subs_) {
        const Micros start = c.start;
        const Micros end = std::max(c.end, start + 1);
        std::string ass = "0,0,Default,,0,0,0,,";
        for (std::size_t i = 0; i < c.text.size(); ++i) {
            const char ch = c.text[i];
            if (ch == '\n')
                ass += "\\N";
            else if (ch == '{')
                ass += "\\{";
            else if (ch == '}')
                ass += "\\}";
            else if (ch == '\\') {
                ass += '\\';
                const unsigned char n1 = i + 1 < c.text.size() ? static_cast<unsigned char>(c.text[i + 1]) : 0;
                const unsigned char n2 = i + 2 < c.text.size() ? static_cast<unsigned char>(c.text[i + 2]) : 0;
                const unsigned char n3 = i + 3 < c.text.size() ? static_cast<unsigned char>(c.text[i + 3]) : 0;
                const bool already = n1 == 0xe2 && n2 == 0x81 && n3 == 0xa0;
                if (!already)
                    ass += "\xe2\x81\xa0";
            } else {
                ass += ch;
            }
        }
        AVSubtitleRect rect{};
        rect.type = SUBTITLE_ASS;
        rect.ass = av_strdup(ass.c_str());
        AVSubtitleRect *rects[1] = {&rect};
        AVSubtitle sub{};
        sub.format = 0;
        sub.start_display_time = 0;
        sub.end_display_time = unsigned(std::max<Micros>(1, (end - start) / 1000));
        sub.pts = start / 1000;
        sub.num_rects = 1;
        sub.rects = rects;
        int n = avcodec_encode_subtitle(senc_, buf.data(), int(buf.size()), &sub);
        av_free(rect.ass);
        rect.ass = nullptr;
        if (n <= 0)
            continue;
        AVPacket *pkt = av_packet_alloc();
        av_new_packet(pkt, n);
        std::memcpy(pkt->data, buf.data(), std::size_t(n));
        pkt->pts = start / 1000;
        pkt->dts = pkt->pts;
        pkt->duration = std::max<std::int64_t>(1, (end - start) / 1000);
        pkt->stream_index = sst_->index;
        av_packet_rescale_ts(pkt, AVRational{1, 1000}, sst_->time_base);
        av_interleaved_write_frame(fmt_, pkt);
        av_packet_free(&pkt);
    }
}

int CopyMuxer::audio_frame_size() const {
    if (!aenc_ || aenc_->frame_size <= 0)
        return 1024;
    return aenc_->frame_size;
}

AVSampleFormat CopyMuxer::audio_format() const { return aenc_ ? aenc_->sample_fmt : AV_SAMPLE_FMT_FLTP; }

void CopyMuxer::drain_audio() {
    if (!aenc_ || !ast_)
        return;
    for (;;) {
        int ret = avcodec_receive_packet(aenc_, pkt_);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return;
        check(ret, "encode audio");
        av_packet_rescale_ts(pkt_, aenc_->time_base, ast_->time_base);
        pkt_->stream_index = ast_->index;
        check(av_interleaved_write_frame(fmt_, pkt_), "mux audio");
    }
}

void CopyMuxer::video_packet(AVPacket *pkt) {
    if (!pkt || !vst_)
        return;
    pkt->stream_index = vst_->index;
    pkt->pos = -1;
    check(av_interleaved_write_frame(fmt_, pkt), "mux video");
}

void CopyMuxer::audio_packet(AVPacket *pkt) {
    if (!pkt || !ast_ || aenc_)
        return;
    pkt->stream_index = ast_->index;
    pkt->pos = -1;
    check(av_interleaved_write_frame(fmt_, pkt), "mux copied audio");
}

void CopyMuxer::audio_frame(AVFrame *frame) {
    if (!aenc_)
        return;
    check(avcodec_send_frame(aenc_, frame), "send audio");
    drain_audio();
}

void CopyMuxer::finish() {
    if (finished_)
        return;
    finished_ = true;
    if (aenc_) {
        avcodec_send_frame(aenc_, nullptr);
        drain_audio();
    }
    write_subtitles();
    check(av_write_trailer(fmt_), "trailer");
}

}  // namespace lve
