// SPDX-License-Identifier: GPL-3.0-or-later
#include "nested.hpp"

#include "project_io.hpp"

#include <atomic>
#include <regex>
#include <set>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace lve {

namespace {
std::atomic<int> g_opened{0}, g_audio_opened{0};
thread_local std::vector<int> g_nest_stack;
constexpr int kMaxNest = 16;

struct NestScope {
    bool held = false;
    explicit NestScope(int sequence) { held = nested_enter(sequence); }
    ~NestScope() {
        if (held)
            nested_leave();
    }
    NestScope(const NestScope &) = delete;
    NestScope &operator=(const NestScope &) = delete;
};
}

bool nested_can_enter(int sequence) {
    if (int(g_nest_stack.size()) >= kMaxNest)
        return false;
    return std::find(g_nest_stack.begin(), g_nest_stack.end(), sequence) == g_nest_stack.end();
}

bool nested_enter(int sequence) {
    if (!nested_can_enter(sequence))
        return false;
    g_nest_stack.push_back(sequence);
    return true;
}

void nested_leave() {
    if (!g_nest_stack.empty())
        g_nest_stack.pop_back();
}

int NestedSource::opened() { return g_opened.load(); }
int NestedAudio::opened() { return g_audio_opened.load(); }

std::string nested_signature(const Project &p, int sequence) {
    Project view = p.with_sequence_open(sequence);
    if (view.sequence_id != sequence)
        return "missing";
    Project q;
    q.width = view.width;
    q.height = view.height;
    q.fps_num = view.fps_num;
    q.fps_den = view.fps_den;
    q.sample_rate = view.sample_rate;
    q.precision = view.precision;
    q.sequence_id = view.sequence_id;
    q.sequence_name = "s";
    q.tracks = view.tracks;
    q.in_point = q.out_point = -1;
    for (const Sequence &s : view.sequences)
        if (view.sequence_contains(sequence, s.id)) {
            Sequence c = s;
            c.name = "s";  // a rename doesn't change the picture
            c.markers.clear();
            q.sequences.push_back(std::move(c));
        }
    std::string x = project_to_xml(q, "/");
    // The next free clip id changes with edits anywhere.
    static const std::regex next_id(" next-id=\"[0-9]+\"");
    return std::regex_replace(x, next_id, "");
}

const std::string &NestedSignatures::get(const Project &p, int sequence) {
    if (p.revision() != revision_) {
        sig_.clear();
        revision_ = p.revision();
    }
    auto it = sig_.find(sequence);
    if (it == sig_.end())
        it = sig_.emplace(sequence, nested_signature(p, sequence)).first;
    return it->second;
}

NestedSource::NestedSource(const Project &parent, int sequence, const CompositorOptions &po)
    : view_(parent.with_sequence_open(sequence)), seq_(sequence) {
    if (view_.sequence_id != sequence)
        throw AvError("no such sequence");
    fmt_ = po.depth > 8 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
    w_ = std::max(2, int(std::lround(parent.width * po.scale)) & ~1);
    h_ = std::max(2, int(std::lround(parent.height * po.scale)) & ~1);
    if (!nested_can_enter(sequence)) {
        blocked_ = true;
        return;
    }
    CompositorOptions o = po;
    o.output_lut.clear();  // the outer picture gets it, once
    o.gpu_grade = false;   // nested pictures are graded on the CPU path
    // ram_grade stays as the parent asked: export keeps nested looks in RAM.
    o.out_format = fmt_;
    comp_ = std::make_unique<Compositor>(view_, o);
    ++g_opened;
}

const AVFrame *NestedSource::frame_at(Micros t) {
    if (blocked_ || !comp_) {
        if (!black_)
            black_ = solid_frame(w_, h_, fmt_, 0x000000);
        return black_.get();
    }
    NestScope scope(seq_);
    if (!scope.held) {
        if (!black_)
            black_ = solid_frame(w_, h_, fmt_, 0x000000);
        return black_.get();
    }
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

NestedAudio::NestedAudio(const Project &parent, int sequence) : view_(parent.with_sequence_open(sequence)), seq_(sequence) {
    if (view_.sequence_id != sequence)
        throw AvError("no such sequence");
    if (!nested_can_enter(sequence)) {
        blocked_ = true;
        return;
    }
    mix_ = std::make_unique<AudioMixer>(view_, AV_SAMPLE_FMT_FLT, 1024);
    ++g_audio_opened;
}

void NestedAudio::read_samples(std::int64_t sample, int n, float *out) {
    if (blocked_ || !mix_) {
        std::memset(out, 0, std::size_t(n) * 2 * sizeof(float));
        return;
    }
    NestScope scope(seq_);
    if (!scope.held) {
        std::memset(out, 0, std::size_t(n) * 2 * sizeof(float));
        return;
    }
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
