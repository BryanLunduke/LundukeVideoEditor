// SPDX-License-Identifier: GPL-3.0-or-later

#include "writer.hpp"

#include <cstdlib>

namespace lve {

Writer::Writer(const std::string &path, const WriterOptions &o) {
    check(avformat_alloc_output_context2(&fmt_, nullptr, nullptr, path.c_str()), "output " + path);
    pkt_ = av_packet_alloc();
    if (o.video) {
        const AVCodec *codec = avcodec_find_encoder_by_name("libx264");
        if (!codec)
            throw AvError("libx264 encoder missing");
        venc_ = avcodec_alloc_context3(codec);
        venc_->width = o.width;
        venc_->height = o.height;
        venc_->pix_fmt = AV_PIX_FMT_YUV420P;
        venc_->time_base = av_inv_q(o.fps);
        venc_->framerate = o.fps;
        venc_->gop_size = o.gop;
        venc_->sample_aspect_ratio = AVRational{1, 1};
        venc_->color_range = AVCOL_RANGE_MPEG;
        venc_->thread_count = 0;
        if (const char *env = std::getenv("LVE_X264_THREADS"))
            venc_->thread_count = std::atoi(env);
        if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
            venc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        av_opt_set(venc_->priv_data, "preset", o.x264_preset.c_str(), 0);
        av_opt_set_int(venc_->priv_data, "crf", o.crf, 0);
        if (o.gop == 1)
            av_opt_set(venc_->priv_data, "x264-params", "keyint=1", 0);
        check(avcodec_open2(venc_, codec, nullptr), "open x264");
        vst_ = avformat_new_stream(fmt_, nullptr);
        avcodec_parameters_from_context(vst_->codecpar, venc_);
        vst_->time_base = venc_->time_base;
        vst_->avg_frame_rate = o.fps;
    }
    if (o.audio) {
        const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
        aenc_ = avcodec_alloc_context3(codec);
        aenc_->sample_rate = 48000;
        aenc_->sample_fmt = AV_SAMPLE_FMT_FLTP;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&aenc_->ch_layout, &stereo);
        aenc_->bit_rate = o.audio_bitrate;
        aenc_->time_base = AVRational{1, 48000};
        if (fmt_->oformat->flags & AVFMT_GLOBALHEADER)
            aenc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        check(avcodec_open2(aenc_, codec, nullptr), "open aac");
        ast_ = avformat_new_stream(fmt_, nullptr);
        avcodec_parameters_from_context(ast_->codecpar, aenc_);
        ast_->time_base = aenc_->time_base;
    }
    if (!(fmt_->oformat->flags & AVFMT_NOFILE))
        check(avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE), "write " + path);
    AVDictionary *opts = nullptr;
    av_dict_set(&opts, "movflags", "+faststart", 0);
    const int ret = avformat_write_header(fmt_, &opts);
    av_dict_free(&opts);
    check(ret, "write header");
}

Writer::~Writer() {
    if (!finished_) {
        try {
            finish();
        } catch (...) {
        }
    }
    avcodec_free_context(&venc_);
    avcodec_free_context(&aenc_);
    if (fmt_ && !(fmt_->oformat->flags & AVFMT_NOFILE))
        avio_closep(&fmt_->pb);
    avformat_free_context(fmt_);
    av_packet_free(&pkt_);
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
    frame->pict_type = AV_PICTURE_TYPE_NONE;
    check(avcodec_send_frame(venc_, frame), "send video");
    drain(venc_, vst_);
}

void Writer::audio(AVFrame *frame) {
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
