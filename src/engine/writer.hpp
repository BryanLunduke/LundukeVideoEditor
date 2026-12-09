// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An MP4 (or M4A) writer: one H.264 video stream and/or one AAC audio stream.

#include "av.hpp"

#include <string>

namespace lve {

struct WriterOptions {
    int width = 1920;
    int height = 1080;
    AVRational fps{30, 1};
    bool video = true;
    bool audio = true;
    std::string x264_preset = "veryfast";
    int crf = 20;
    int gop = 60;             // 1 = all-intra (proxies)
    int audio_bitrate = 192000;
};

class Writer {
public:
    Writer(const std::string &path, const WriterOptions &options);
    ~Writer();
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;

    // pts in 1/fps units. Frame must be yuv420p at the writer size.
    void video(AVFrame *frame);
    // fltp stereo 48 kHz, audio_frame_size() samples, pts in samples.
    void audio(AVFrame *frame);
    int audio_frame_size() const { return aenc_ ? aenc_->frame_size : 1024; }
    void finish();

private:
    void drain(AVCodecContext *enc, AVStream *st);

    AVFormatContext *fmt_ = nullptr;
    AVCodecContext *venc_ = nullptr;
    AVCodecContext *aenc_ = nullptr;
    AVStream *vst_ = nullptr;
    AVStream *ast_ = nullptr;
    AVPacket *pkt_ = nullptr;
    bool finished_ = false;
};

}  // namespace lve
