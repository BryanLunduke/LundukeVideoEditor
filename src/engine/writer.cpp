// SPDX-License-Identifier: GPL-3.0-or-later

#include "writer.hpp"

extern "C" {
#include <libavutil/display.h>
}

#include <cstdlib>
#include <cstring>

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
    const void *configs = nullptr;
    int n = 0;
    if (avcodec_get_supported_config(ctx, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &configs, &n) < 0 || !configs ||
        n <= 0)
        return AV_SAMPLE_FMT_FLTP;
    const auto *fmts = static_cast<const AVSampleFormat *>(configs);
    for (AVSampleFormat want : {AV_SAMPLE_FMT_FLTP, AV_SAMPLE_FMT_FLT, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_S16,
                                AV_SAMPLE_FMT_S32P, AV_SAMPLE_FMT_S16P})
        for (int i = 0; i < n; ++i)
            if (fmts[i] == want)
                return want;
    return fmts[0];
}

}  // namespace

bool Writer::encoder_available(const std::string &name) { return avcodec_find_encoder_by_name(name.c_str()) != nullptr; }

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
    avcodec_free_context(&aenc_);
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
    if (o.video) {
        const AVCodec *codec = avcodec_find_encoder_by_name(o.video_codec.c_str());
        if (!codec)
            throw AvError("the " + o.video_codec + " encoder is not available");
        venc_ = avcodec_alloc_context3(codec);
        venc_->width = o.width;
        venc_->height = o.height;
        venc_->pix_fmt = o.pix_fmt;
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
    check(avcodec_send_frame(venc_, frame), "send video");
    drain(venc_, vst_);
}

void Writer::audio(AVFrame *frame) {
    if (!aenc_)
        return;
    check(avcodec_send_frame(aenc_, frame), "send audio");
    drain(aenc_, ast_);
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
    check(av_write_trailer(fmt_), "trailer");
}

}  // namespace lve
