// SPDX-License-Identifier: GPL-3.0-or-later
#include "nested.hpp"

#include <algorithm>
#include <cstring>

namespace lve {

NestedSource::NestedSource(const Project &parent, int sequence, const CompositorOptions &po)
    : view_(parent.with_sequence_open(sequence)) {
    if (view_.sequence_id != sequence)
        throw AvError("no such sequence");
    CompositorOptions o = po;
    o.output_lut.clear();  // the outer picture gets it, once
    fmt_ = po.depth > 8 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
    o.out_format = fmt_;
    comp_ = std::make_unique<Compositor>(view_, o);
}

const AVFrame *NestedSource::frame_at(Micros t) {
    cur_ = comp_->render(std::max<Micros>(0, t));
    return cur_.get();
}

ColourTags NestedSource::colour() const {
    ColourTags c;
    c.matrix = AVCOL_SPC_BT709;
    c.range = AVCOL_RANGE_MPEG;
    c.primaries = AVCOL_PRI_BT709;
    c.trc = AVCOL_TRC_BT709;
    return c;
}

NestedAudio::NestedAudio(const Project &parent, int sequence) : view_(parent.with_sequence_open(sequence)) {
    if (view_.sequence_id != sequence)
        throw AvError("no such sequence");
    mix_ = std::make_unique<AudioMixer>(view_, AV_SAMPLE_FMT_FLT, 1024);
}

void NestedAudio::read_samples(std::int64_t sample, int n, float *out) {
    const std::int64_t have = std::int64_t(buf_.size() / 2);
    if (buf_start_ < 0 || sample < buf_start_ || sample > buf_start_ + have + AudioSource::kRate) {
        mix_->seek(sample * kSecond / AudioSource::kRate);
        buf_.clear();
        buf_start_ = sample;
    }
    // Drop what is before `sample`, then mix until n samples are there.
    for (;;) {
        const std::int64_t skip = std::min<std::int64_t>(sample - buf_start_, std::int64_t(buf_.size() / 2));
        if (skip > 0) {
            buf_.erase(buf_.begin(), buf_.begin() + std::ptrdiff_t(skip * 2));
            buf_start_ += skip;
        }
        if (buf_start_ == sample && std::int64_t(buf_.size() / 2) >= n)
            break;
        FramePtr f = mix_->next();
        if (!f || f->nb_samples <= 0) {
            buf_.resize(buf_.size() + std::size_t(n) * 2, 0.f);
            continue;
        }
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        buf_.insert(buf_.end(), d, d + std::size_t(f->nb_samples) * 2);
    }
    std::memcpy(out, buf_.data(), std::size_t(n) * 2 * sizeof(float));
}

}  // namespace lve
