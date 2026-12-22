// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Mixes the audio tracks through one libavfilter graph:
//   abuffer (one per audio track) -> volume -> amix [-> post] -> aformat -> abuffersink
// Clip volume, fades, crossfades and per-clip effects (equalizer, noise
// reduction) are applied while filling each track's block. Track volume,
// mute and solo live in the graph and change without a rebuild.

#include "av.hpp"
#include "media.hpp"
#include "timeline.hpp"
#include "nested_sig.hpp"

#include <array>
#include <set>
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lve {

class AudioMixer : public SampleSource {
public:
    // frame_size: samples per output frame (1024 for AAC). `post` is extra
    // filter text after the mix (export loudness normalisation).
    AudioMixer(const Project &project, AVSampleFormat out_format, int frame_size, const std::string &post = {});
    ~AudioMixer();
    AudioMixer(const AudioMixer &) = delete;
    AudioMixer &operator=(const AudioMixer &) = delete;

    // Start mixing at timeline time t.
    void seek(Micros t);
    // The next frame_size samples. pts is in samples (1/48000) from 0.
    FramePtr next();
    // The project (the object passed in) changed: pick up track volume,
    // mute and solo, and rebuild if tracks came or went.
    void project_changed();
    // Live track volume (0 = mute). Returns false if the filter refused.
    bool set_track_volume(int track_id, double volume);

    Micros position() const;
    // Peak level of the last frame, per channel, 0..1+ (for meters).
    float peak(int channel) const { return peaks_[std::size_t(channel & 1)]; }
    static constexpr int kRate = AudioSource::kRate;
    // Output samples by which the speed-change filter runs early (FW10).
    static std::int64_t tempo_lag(double speed);
    static constexpr const char *kLoudnorm = "loudnorm=I=-14:TP=-1.5:LRA=11,aresample=48000";
    // Perf round 5B: opened clip decoders still held (bounded by eviction).
    std::size_t open_sources() const { return sources_.size(); }
    bool direct_mix() const { return direct_; }
    // ShuttleAudio: timeline mix by sample number (seeks when not sequential).
    void read_samples(std::int64_t sample, int n, float *out) override;

private:
    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        double z1[2] = {0, 0}, z2[2] = {0, 0};
        float run(float x, int ch);
    };
    struct ClipState {
        std::int64_t next_src = INT64_MIN;  // expected next source sample
        std::int64_t next_off = INT64_MIN;  // expected next timeline offset (speed changes)
        std::int64_t drop = 0;              // output samples still to throw away (pre-roll)
        std::string fx_key;
        std::array<Biquad, 3> eq;
        bool eq_on = false;
        AVFilterGraph *dn = nullptr;  // noise reduction, compressor, speed
        AVFilterContext *dn_in = nullptr, *dn_out = nullptr;
        std::int64_t dn_fed = 0;  // next source sample to feed
        std::int64_t dn_pts = 0;
        std::vector<float> dn_fifo;  // output samples from next_src on
        double duck_env = 1.0;       // clip-level duck gain, 1 = no duck
        ~ClipState() { avfilter_graph_free(&dn); }
    };

    void build();
    void fill(const Track &track, std::int64_t at, int n, float *out);
    // n samples of a clip from `off` timeline samples after its start.
    void read_clip(const Clip &c, std::int64_t off, int n, float *out);
    SampleSource &source(const Clip &clip);
    std::string track_signature() const;
    void evict_sources(Micros t);
    bool needs_graph() const;
    FramePtr next_direct();
    FramePtr next_graph();
    void mix_block(float *dst, int n);
    void apply_peaks(const float *interleaved, int n);

    const Project &project_;
    AVSampleFormat out_format_;
    int frame_size_;
    std::string post_;
    AVFilterGraph *graph_ = nullptr;
    std::vector<AVFilterContext *> inputs_;
    std::vector<int> input_track_;
    std::string signature_;
    AVFilterContext *sink_ = nullptr;
    std::map<int, std::pair<std::string, std::unique_ptr<SampleSource>>> sources_;
    NestedSignatures nested_sigs_;
    std::map<int, std::unique_ptr<ClipState>> states_;
    std::map<int, std::string> failed_;  // clip -> path that could not be read
    std::int64_t pos_ = 0;      // next sample to feed, timeline samples
    std::int64_t out_pts_ = 0;  // next output pts
    std::int64_t in_pts_ = 0;
    std::vector<float> scratch_;
    std::vector<float> scratch2_;
    std::array<std::atomic<float>, 2> peaks_{};
    double duck_env_ = 1.0;    // current bed gain, 1 = no duck
    double voice_hold_ = 0.0;  // last voice peak
    bool direct_ = false;
    std::vector<float> mix_;
    std::vector<std::vector<float>> track_bufs_;
    std::vector<int> track_ids_;
    std::map<int, std::size_t> clip_cursor_;  // track id -> first clip that may overlap
    FramePtr out_hold_;
    Micros keep_window_ = kSecond;
};

}  // namespace lve
