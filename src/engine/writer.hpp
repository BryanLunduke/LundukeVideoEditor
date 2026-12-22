// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A media file writer: one video stream and/or one audio stream. The
// container comes from the file name (.mp4, .mkv, .webm, .mp3, .flac,
// .opus, .wav); the codecs are chosen by name.

#include "av.hpp"
#include "captions.hpp"
#include "colour.hpp"
#include "timeline.hpp"

#include <string>
#include <vector>

namespace lve {

struct WriterOptions {
    int width = 1920;
    int height = 1080;
    AVRational fps{30, 1};
    bool video = true;
    bool audio = true;
    // libx264, libx265, libvpx-vp9, libsvtav1, libaom-av1, prores_ks, dnxhd,
    // ffv1, png, tiff (image sequences: a %06d pattern in the path).
    std::string video_codec = "libx264";
    std::string audio_codec = "aac";      // aac, libopus, flac, libmp3lame, pcm_s16le, pcm_s24le
    // Encoder profile: prores_ks proxy / lt / standard / hq / 4444 / 4444xq,
    // dnxhd dnxhr_lb / dnxhr_sq / dnxhr_hq / dnxhr_hqx / dnxhr_444.
    std::string profile;
    // x264 preset name; for the others "veryfast"/"medium"/"slow" map to
    // their own speed settings.
    std::string x264_preset = "veryfast";
    int crf = 20;
    int gop = 60;  // 1 = all-intra (proxies)
    int audio_bitrate = 192000;
    int threads = 0;  // 0 = automatic
    // Tag the video as needing this clockwise turn on playback (0, 90, 180,
    // 270), the way phones store portrait video. Tests use it.
    int rotation = 0;
    // Pixel format given to the encoder (frames must match) and the colour
    // tags written to the file. The default is the working space.
    AVPixelFormat pix_fmt = AV_PIX_FMT_YUV420P;
    ColourTags colour{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    // Soft subtitle stream: mov_text (MP4/MOV), srt (MKV) or webvtt (WebM).
    // Empty codec = no subtitle stream. Cues are written in finish().
    std::string subtitle_codec;
    std::vector<Cue> subtitles;
    Micros subtitle_origin = 0;  // export start; cue times are shifted by this
    // Container chapters (AVChapter). Empty = none.
    std::vector<Marker> chapters;
    Micros chapter_origin = 0;
    Micros chapter_end = -1;
};

class Writer {
public:
    Writer(const std::string &path, const WriterOptions &options);
    ~Writer();
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;

    // pts in 1/fps units. Frame must be in pix_fmt at the writer size.
    void video(AVFrame *frame);
    // Stereo 48 kHz in audio_format(), audio_frame_size() samples, pts in samples.
    void audio(AVFrame *frame);
    int audio_frame_size() const;
    AVSampleFormat audio_format() const { return aenc_ ? aenc_->sample_fmt : AV_SAMPLE_FMT_FLTP; }
    bool has_video() const { return venc_ != nullptr; }
    bool has_audio() const { return aenc_ != nullptr; }
    void finish();
    bool has_subtitles() const { return sst_ != nullptr; }

    // Is this encoder in the FFmpeg we run on?
    static bool encoder_available(const std::string &name);
    // Perf round 1 (item 15): VA-API or NVENC encoders.
    static bool is_hardware_codec(const std::string &name);
    // The hardware H.264 encoder that works on this machine, or "".
    static std::string hardware_h264_encoder();
    static std::string hardware_hevc_encoder();
    static std::string vaapi_device();  // LVE_VAAPI_DEVICE, else /dev/dri/renderD128

private:
    void open(const std::string &path, const WriterOptions &o);
    void release();
    void drain(AVCodecContext *enc, AVStream *st);

    AVFormatContext *fmt_ = nullptr;
    AVCodecContext *venc_ = nullptr;
    AVCodecContext *aenc_ = nullptr;
    AVStream *vst_ = nullptr;
    AVStream *ast_ = nullptr;
    AVStream *sst_ = nullptr;
    AVCodecContext *senc_ = nullptr;
    std::vector<Cue> pending_subs_;
    void write_subtitles();
    void write_chapters(const WriterOptions &o);
    AVPacket *pkt_ = nullptr;
    AVBufferRef *hw_device_ = nullptr;  // VA-API
    AVBufferRef *hw_frames_ = nullptr;
    struct SwsContext *hw_sws_ = nullptr;
    FramePtr nv12_;
    bool finished_ = false;
    bool header_ = false;
};

// Round 5C: mux stream-copied (and boundary re-encoded) packets, optional
// AAC encode or AAC packet copy, soft subtitles and chapters.
struct CopyMuxOptions {
    const AVCodecParameters *video = nullptr;
    AVRational video_tb{1, 30};
    AVRational fps{30, 1};
    const AVCodecParameters *audio_copy = nullptr;  // AAC passthrough
    AVRational audio_copy_tb{1, 48000};
    bool encode_audio = false;
    std::string audio_codec = "aac";
    int audio_bitrate = 192000;
    std::string subtitle_codec;
    std::vector<Cue> subtitles;
    std::vector<Marker> chapters;
    Micros chapter_origin = 0;
    Micros chapter_end = -1;
};

class CopyMuxer {
public:
    CopyMuxer(const std::string &path, const CopyMuxOptions &options);
    ~CopyMuxer();
    CopyMuxer(const CopyMuxer &) = delete;
    CopyMuxer &operator=(const CopyMuxer &) = delete;

    void video_packet(AVPacket *pkt);
    void audio_packet(AVPacket *pkt);
    void audio_frame(AVFrame *frame);
    int audio_frame_size() const;
    AVSampleFormat audio_format() const;
    AVRational video_time_base() const { return vst_ ? vst_->time_base : AVRational{1, 30}; }
    AVRational audio_time_base() const { return ast_ ? ast_->time_base : AVRational{1, 48000}; }
    bool copying_audio() const { return ast_ && !aenc_; }
    bool encoding_audio() const { return aenc_ != nullptr; }
    void finish();

private:
    void open(const std::string &path, const CopyMuxOptions &o);
    void release();
    void write_chapters(const CopyMuxOptions &o);
    void write_subtitles();
    void drain_audio();

    AVFormatContext *fmt_ = nullptr;
    AVStream *vst_ = nullptr;
    AVStream *ast_ = nullptr;
    AVStream *sst_ = nullptr;
    AVCodecContext *aenc_ = nullptr;
    AVCodecContext *senc_ = nullptr;
    std::vector<Cue> pending_subs_;
    AVPacket *pkt_ = nullptr;
    bool finished_ = false;
    bool header_ = false;
};

// Prepend H.264 / HEVC parameter sets from extradata onto an AVCC packet.
bool prepend_codec_params(AVPacket *pkt, const AVCodecParameters *par);
// Convert an Annex-B packet to length-prefixed NALs (no-op if already AVCC).
bool packet_to_avcc(AVPacket *pkt, AVCodecID id = AV_CODEC_ID_NONE);

}  // namespace lve
