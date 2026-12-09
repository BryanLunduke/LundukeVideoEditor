// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Decoders for one media file. A VideoSource hands out the frame shown at a
// source time; an AudioSource hands out 48 kHz stereo float samples at a
// source time. Both read forward when they can and seek when they must.

#include "av.hpp"
#include "timeline.hpp"

#include <deque>
#include <string>
#include <vector>

namespace lve {

class VideoSource {
public:
    explicit VideoSource(const std::string &path, int threads = 0);
    ~VideoSource();
    VideoSource(const VideoSource &) = delete;
    VideoSource &operator=(const VideoSource &) = delete;

    // The frame on screen at source time t (the last frame with pts <= t).
    // The returned frame is owned by the source and valid until the next call.
    const AVFrame *frame_at(Micros t);

    int width() const { return dec_->width; }
    int height() const { return dec_->height; }
    AVPixelFormat pix_fmt() const { return dec_->pix_fmt; }
    AVRational sar() const;
    Micros duration() const;
    int seeks() const { return seeks_; }
    int decoded() const { return decoded_; }

private:
    bool decode_next(AVFrame *out);
    Micros pts_of(const AVFrame *f) const;
    void seek(Micros t);

    AVFormatContext *fmt_ = nullptr;
    AVCodecContext *dec_ = nullptr;
    AVPacket *pkt_ = nullptr;
    int stream_ = -1;
    bool eof_ = false;
    FramePtr cur_;
    FramePtr next_;
    Micros cur_pts_ = INT64_MIN;
    Micros next_pts_ = INT64_MIN;
    int seeks_ = 0;
    int decoded_ = 0;
};

class AudioSource {
public:
    static constexpr int kRate = 48000;
    explicit AudioSource(const std::string &path);
    ~AudioSource();
    AudioSource(const AudioSource &) = delete;
    AudioSource &operator=(const AudioSource &) = delete;

    // n stereo frames (2n floats, interleaved) starting at source time t.
    // Past the end, the rest is silence.
    void read(Micros t, int n, float *out);
    // The same, by sample number (exact, for back-to-back reads).
    void read_samples(std::int64_t sample, int n, float *out);
    int seeks() const { return seeks_; }

private:
    bool decode_more();
    void seek(std::int64_t sample);

    AVFormatContext *fmt_ = nullptr;
    AVCodecContext *dec_ = nullptr;
    SwrContext *swr_ = nullptr;
    AVPacket *pkt_ = nullptr;
    AVFrame *frame_ = nullptr;
    int stream_ = -1;
    bool eof_ = false;
    // Decoded samples [fifo_start_, fifo_start_ + fifo_.size()/2).
    std::vector<float> fifo_;
    std::int64_t fifo_start_ = 0;
    bool positioned_ = false;
    int seeks_ = 0;
};

// Probe a file for the media bin. Returns false (and sets error) if it is
// not something we can use.
bool probe_media(const std::string &path, MediaItem &out, std::string *error);

// Decode a still image (PNG, JPEG, WebP, ...) to straight-alpha BGRA,
// scaled by `scale` (or to exactly w x h when both are > 0).
FramePtr load_image(const std::string &path, double scale, int w = 0, int h = 0);
// Size of a still image without keeping it.
bool image_size(const std::string &path, int &w, int &h);

}  // namespace lve
