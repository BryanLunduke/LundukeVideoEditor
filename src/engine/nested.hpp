// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// FW8: a nested sequence as a source. The picture is the sequence rendered
// by its own compositor (in the parent's working format, BT.709 limited, so
// the parent takes it as it is); the sound is its own mix. Each nested
// segment gets its own filter graph, as any clip does.

#include "audio_mixer.hpp"
#include "compositor.hpp"
#include "media.hpp"
#include "nested_sig.hpp"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lve {

class NestedSource : public FrameSource {
public:
    NestedSource(const Project &parent, int sequence, const CompositorOptions &parent_options);
    const AVFrame *frame_at(Micros t) override;
    int width() const override { return comp_ ? comp_->width() : w_; }
    int height() const override { return comp_ ? comp_->height() : h_; }
    AVPixelFormat pix_fmt() const override { return fmt_; }
    AVRational sar() const override { return {1, 1}; }
    ColourTags colour() const override;
    // How many nested renderers have been opened (tests).
    static int opened();

private:
    Project view_;
    AVPixelFormat fmt_;
    std::unique_ptr<Compositor> comp_;
    FramePtr cur_;
    FramePtr black_;
    int seq_ = 0;
    int w_ = 2, h_ = 2;
    bool blocked_ = false;
};

// Runtime nest stack: a programmatic cycle or a nest deeper than the cap
// is refused so the renderer cannot hang or stack-overflow.
bool nested_can_enter(int sequence);
bool nested_enter(int sequence);
void nested_leave();

class NestedAudio : public SampleSource {
public:
    NestedAudio(const Project &parent, int sequence);
    void read_samples(std::int64_t sample, int n, float *out) override;
    static int opened();  // tests

private:
    Project view_;
    std::unique_ptr<AudioMixer> mix_;
    std::vector<float> buf_;  // interleaved stereo from buf_start_
    std::int64_t buf_start_ = -1;
    int seq_ = 0;
    bool blocked_ = false;
};

}  // namespace lve
