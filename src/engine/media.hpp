// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Decoders for one media file. A VideoSource hands out the frame shown at a
// source time; an AudioSource hands out 48 kHz stereo float samples at a
// source time. Both read forward when they can and seek when they must.

#include "av.hpp"
#include "colour.hpp"
#include "timeline.hpp"

#include <deque>
#include <string>
#include <vector>

namespace lve {

// Anything the compositor can take pictures from: a media file
// (VideoSource) or another sequence (a nested sequence, FW8).
class FrameSource {
public:
    virtual ~FrameSource() = default;
    virtual const AVFrame *frame_at(Micros t) = 0;
    virtual int width() const = 0;
    virtual int height() const = 0;
    virtual AVPixelFormat pix_fmt() const = 0;
    virtual AVRational sar() const = 0;
    // The file's colour tags as stored (unspecified where it says nothing).
    virtual ColourTags colour() const = 0;
};

class VideoSource : public FrameSource {
public:
    explicit VideoSource(const std::string &path, int threads = 0);
    ~VideoSource() override;
    VideoSource(const VideoSource &) = delete;
    VideoSource &operator=(const VideoSource &) = delete;

    // The frame on screen at source time t (the last frame with pts <= t).
    // The returned frame is owned by the source and valid until the next call.
    // Frames come upright: a camera's rotation flag (portrait phone video)
    // is applied here, so thumbnails, proxies, preview and export agree.
    const AVFrame *frame_at(Micros t) override;

    // Upright size (width and height swap for a 90 or 270 degree turn).
    int width() const override { return quarter_turn() ? dec_->height : dec_->width; }
    int height() const override { return quarter_turn() ? dec_->width : dec_->height; }
    AVPixelFormat pix_fmt() const override { return dec_->pix_fmt; }
    AVRational sar() const override;
    ColourTags colour() const override;
    // Field order as stored: AV_FIELD_PROGRESSIVE, _TT, _BB, ... or UNKNOWN.
    AVFieldOrder field_order() const;
    // Average frame rate of the stream (0/1 if unknown).
    AVRational frame_rate() const;
    // Clockwise turn applied to the decoded frames: 0, 90, 180 or 270.
    int rotation() const { return rotation_; }
    Micros duration() const;
    int seeks() const { return seeks_; }
    int decoded() const { return decoded_; }
    // Sequential reading (FW11 conform): the frame after the one last
    // returned, or null at the end; pts() is the source time of the frame
    // last returned by frame_at() or next_frame().
    const AVFrame *next_frame();
    Micros pts() const { return cur_pts_; }

private:
    bool decode_next(AVFrame *out);
    Micros pts_of(const AVFrame *f) const;
    void seek(Micros t);
    const AVFrame *decoded_at(Micros t);
    const AVFrame *upright(const AVFrame *f);
    bool quarter_turn() const { return rotation_ == 90 || rotation_ == 270; }

    int rotation_ = 0;
    AVFilterGraph *rot_graph_ = nullptr;
    AVFilterContext *rot_in_ = nullptr, *rot_out_ = nullptr;
    int rot_w_ = 0, rot_h_ = 0, rot_fmt_ = -1;
    FramePtr rotated_;
    const AVFrame *rotated_from_ = nullptr;
    Micros rotated_pts_ = INT64_MIN;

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

// Stereo float samples at 48 kHz by sample number (a file, or a nested
// sequence's mix for FW8).
class SampleSource {
public:
    virtual ~SampleSource() = default;
    virtual void read_samples(std::int64_t sample, int n, float *out) = 0;
};

class AudioSource : public SampleSource {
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
    void read_samples(std::int64_t sample, int n, float *out) override;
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

// Clockwise degrees (0, 90, 180, 270) a stream asks to be turned on
// playback (its display matrix), the way ffmpeg's autorotate reads it.
int stream_rotation(const AVStream *st);

// Probe a file for the media bin. Returns false (and sets error) if it is
// not something we can use.
bool probe_media(const std::string &path, MediaItem &out, std::string *error);

// Decode a still image (PNG, JPEG, WebP, ...) to straight-alpha BGRA,
// scaled by `scale` (or to exactly w x h when both are > 0).
FramePtr load_image(const std::string &path, double scale, int w = 0, int h = 0);
// Size of a still image without keeping it.
bool image_size(const std::string &path, int &w, int &h);

}  // namespace lve
