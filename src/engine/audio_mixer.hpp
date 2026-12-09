// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Mixes the audio tracks through one libavfilter graph:
//   abuffer (one per audio track) -> volume -> amix -> aformat -> abuffersink
// Clip volume is applied while filling each track's block; track volume and
// mute live in the graph and change without a rebuild (send_command).

#include "av.hpp"
#include "media.hpp"
#include "timeline.hpp"

#include <map>
#include <memory>
#include <vector>

namespace lve {

class AudioMixer {
public:
    // frame_size: samples per output frame (1024 for AAC).
    AudioMixer(const Project &project, AVSampleFormat out_format, int frame_size);
    ~AudioMixer();
    AudioMixer(const AudioMixer &) = delete;
    AudioMixer &operator=(const AudioMixer &) = delete;

    // Start mixing at timeline time t.
    void seek(Micros t);
    // The next frame_size samples. pts is in samples (1/48000) from 0.
    FramePtr next();
    // Live track volume (0 = mute). Returns false if the filter refused.
    bool set_track_volume(int track_id, double volume);

    Micros position() const;
    static constexpr int kRate = AudioSource::kRate;

private:
    void build();
    void fill(const Track &track, std::int64_t at, int n, float *out);
    AudioSource &source(const Clip &clip);

    const Project &project_;
    AVSampleFormat out_format_;
    int frame_size_;
    AVFilterGraph *graph_ = nullptr;
    std::vector<AVFilterContext *> inputs_;
    std::vector<int> input_track_;
    AVFilterContext *sink_ = nullptr;
    std::map<int, std::unique_ptr<AudioSource>> sources_;
    std::int64_t pos_ = 0;       // next sample to feed, timeline samples
    std::int64_t out_pts_ = 0;   // next output pts
    std::int64_t in_pts_ = 0;
    std::vector<float> block_;
    std::vector<float> scratch_;
};

}  // namespace lve
