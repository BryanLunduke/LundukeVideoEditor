// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Decoders for one media file. A VideoSource hands out the frame shown at a
// source time; an AudioSource hands out 48 kHz stereo float samples at a
// source time. Both read forward when they can and seek when they must.

#include "av.hpp"
#include "colour.hpp"
#include "frame_cache.hpp"
#include "timeline.hpp"

#include <deque>
#include <list>
#include <map>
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
    explicit VideoSource(const std::string &path, int threads = 0, bool slice_threads = false);
    ~VideoSource() override;
    VideoSource(const VideoSource &) = delete;
    VideoSource &operator=(const VideoSource &) = delete;

    // The frame on screen at source time t (the last frame with pts <= t).
    // The returned frame is owned by the source and valid until the next call.
    // Frames come upright: a camera's rotation flag (portrait phone video)
    // is applied here, so thumbnails, proxies, preview and export agree.
    const AVFrame *frame_at(Micros t) override;
    // Perf round 1 (item 1): the keyframe at or before t, decoded alone
    // (thumbnails). Its source time goes to *pts. Valid until the next call.
    // Perf round 2: keep_decoder leaves the decoder on that keyframe so a
    // following frame_at() can refine forward without seeking again.
    const AVFrame *key_frame_at(Micros t, Micros *pts = nullptr, bool keep_decoder = false);

    // Upright size (width and height swap for a 90 or 270 degree turn).
    int width() const override { return quarter_turn() ? dec_->height : dec_->width; }
    int height() const override { return quarter_turn() ? dec_->width : dec_->height; }
    AVPixelFormat pix_fmt() const override {
        if (sw_pix_fmt_ != AV_PIX_FMT_NONE)
            return sw_pix_fmt_;
        return dec_->pix_fmt;
    }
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
    // Perf round 6B: GOPs decoded once into the reverse ring.
    int gop_fills() const { return gop_fills_; }
    // Perf round 1 (item 8): frames served from the recent-frame cache.
    int cache_hits() const { return cache_hits_; }
    // Keep up to this many bytes of recently decoded frames, so stepping
    // and scrubbing backwards is served from memory instead of a seek and a
    // decode from the keyframe. 0 (the default) keeps none (export, proxies).
    void set_frame_cache_bytes(std::size_t bytes);
    // Perf round 2: share one preview budget across sources; frames may be
    // stored at preview resolution.
    void set_shared_cache(SharedFrameCache *cache);
    void set_cache_preview_size(int w, int h);
    bool hardware_decode() const { return hw_pix_fmt_ != AV_PIX_FMT_NONE; }
    // Perf round 1 (item 12): draft decoding (skips the deblocking filter
    // and takes the decoder's fast paths): softer, blockier pictures for a
    // small preview, decoded faster.
    void set_draft(bool on);
    // Round 4: preview keeps every picture of a GOP in the cache, so a
    // nearby scrub hits RAM. Export leaves this off and still skips
    // non-reference pictures on a forward seek.
    void set_keep_gop(bool on) { keep_gop_ = on; }
    // Reverse playback: decode the GOP that holds t once, then serve later
    // backward steps from the ring.
    void set_reverse(bool on) { reverse_ = on; }
    // Sequential reading (FW11 conform): the frame after the one last
    // returned, or null at the end; pts() is the source time of the frame
    // last returned by frame_at() or next_frame().
    const AVFrame *next_frame();
    Micros pts() const { return cur_pts_; }

private:
    bool decode_next(AVFrame *out);
    Micros pts_of(const AVFrame *f) const;
    void seek(Micros t, bool backward = false);
    const AVFrame *decoded_at(Micros t);
    void remember(const FramePtr &f, Micros pts);
    const AVFrame *cached_at(Micros t) const;
    const AVFrame *ring_at(Micros t) const;
    void fill_reverse_gop(Micros t);
    const AVFrame *upright(const AVFrame *f);
    bool quarter_turn() const { return rotation_ == 90 || rotation_ == 270; }
    bool open_hardware();
    bool download_hw(AVFrame *hw, AVFrame *sw);
    static AVPixelFormat hw_get_format(AVCodecContext *ctx, const AVPixelFormat *fmts);
    FramePtr rotate_direct(const AVFrame *f);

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
    FramePtr key_;
    Micros cur_pts_ = INT64_MIN;
    Micros next_pts_ = INT64_MIN;
    int seeks_ = 0;
    int decoded_ = 0;
    // Item 8 / round 2: frames keyed by timestamp, kept across small seeks.
    struct Cached {
        Micros pts = 0;
        Micros next_pts = INT64_MIN;
        FramePtr frame;
        std::uint64_t tick = 0;
    };
    std::map<Micros, Cached> cache_;
    std::size_t cache_bytes_ = 0, cache_budget_ = 0;
    std::uint64_t cache_tick_ = 0;
    int cache_hits_ = 0;
    SharedFrameCache *shared_ = nullptr;
    mutable FramePtr shared_hit_;
    int cache_pw_ = 0, cache_ph_ = 0;
    SwsContext *cache_sws_ = nullptr;
    AVBufferRef *hw_device_ = nullptr;
    AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE;
    AVPixelFormat sw_pix_fmt_ = AV_PIX_FMT_NONE;
    FramePtr hw_sw_;
    // Item 9: after a forward seek, packets shown before this time are
    // decoded with skip_frame = AVDISCARD_NONREF (nothing needs them).
    Micros skip_until_ = INT64_MIN;
    Micros frame_dur_ = 33333;
    bool keep_gop_ = false;
    bool reverse_ = false;
    bool decoder_stale_ = false;
    int gop_fills_ = 0;
    std::deque<Cached> reverse_ring_;
    static constexpr std::size_t kReverseRing = 64;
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
    // Decoded samples [fifo_start_, fifo_start_ + (fifo_.size()-fifo_off_)/2).
    // Round 2: a read offset instead of erasing the front of the vector.
    std::vector<float> fifo_;
    std::size_t fifo_off_ = 0;
    std::int64_t fifo_start_ = 0;
    std::size_t fifo_avail() const { return fifo_.size() > fifo_off_ ? fifo_.size() - fifo_off_ : 0; }
    void fifo_compact();
    bool positioned_ = false;
    int seeks_ = 0;
};

// Clockwise degrees (0, 90, 180, 270) a stream asks to be turned on
// playback (its display matrix), the way ffmpeg's autorotate reads it.
int stream_rotation(const AVStream *st);

// True when `path` is a local filesystem path, not an FFmpeg protocol URL.
bool local_media_path(const std::string &path);
// Open a local media file with FFmpeg limited to the file protocol.
int open_media_input(AVFormatContext **fmt, const std::string &path);

// Probe a file for the media bin. Returns false (and sets error) if it is
// not something we can use.
bool probe_media(const std::string &path, MediaItem &out, std::string *error);

// Decode a still image (PNG, JPEG, WebP, ...) to straight-alpha BGRA,
// scaled by `scale` (or to exactly w x h when both are > 0).
FramePtr load_image(const std::string &path, double scale, int w = 0, int h = 0);
// Size of a still image without keeping it.
bool image_size(const std::string &path, int &w, int &h);

}  // namespace lve
