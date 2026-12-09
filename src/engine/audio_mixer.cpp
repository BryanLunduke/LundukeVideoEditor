// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_mixer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace lve {

namespace {
constexpr int kBlock = 1024;
}

AudioMixer::AudioMixer(const Project &project, AVSampleFormat out_format, int frame_size)
    : project_(project), out_format_(out_format), frame_size_(frame_size) {
    build();
}

AudioMixer::~AudioMixer() { avfilter_graph_free(&graph_); }

void AudioMixer::build() {
    avfilter_graph_free(&graph_);
    inputs_.clear();
    input_track_.clear();
    graph_ = avfilter_graph_alloc();

    std::vector<const Track *> tracks;
    for (const auto &t : project_.tracks)
        if (t.kind == TrackKind::Audio)
            tracks.push_back(&t);

    std::string desc;
    char buf[256];
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const double v = tracks[i]->muted ? 0.0 : tracks[i]->volume;
        std::snprintf(buf, sizeof buf,
                      "abuffer@a%zu=sample_rate=%d:sample_fmt=flt:channel_layout=stereo:time_base=1/%d,"
                      "volume@v%zu=volume=%.4f:precision=float[m%zu];",
                      i, kRate, kRate, i, v, i);
        desc += buf;
    }
    if (tracks.empty()) {
        std::snprintf(buf, sizeof buf, "abuffer@a0=sample_rate=%d:sample_fmt=flt:channel_layout=stereo:time_base=1/%d[m0];",
                      kRate, kRate);
        desc += buf;
    }
    const std::size_t n = std::max<std::size_t>(1, tracks.size());
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(buf, sizeof buf, "[m%zu]", i);
        desc += buf;
    }
    std::snprintf(buf, sizeof buf,
                  "amix=inputs=%zu:normalize=0:duration=longest:dropout_transition=0,"
                  "aformat=sample_fmts=%s:sample_rates=%d:channel_layouts=stereo,abuffersink@out",
                  n, av_get_sample_fmt_name(out_format_), kRate);
    desc += buf;

    AVFilterInOut *ins = nullptr, *outs = nullptr;
    int ret = avfilter_graph_parse_ptr(graph_, desc.c_str(), &ins, &outs, nullptr);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    check(ret, "parse audio graph " + desc);
    check(avfilter_graph_config(graph_, nullptr), "configure audio graph");
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(buf, sizeof buf, "abuffer@a%zu", i);
        inputs_.push_back(avfilter_graph_get_filter(graph_, buf));
        input_track_.push_back(i < tracks.size() ? tracks[i]->id : 0);
    }
    sink_ = avfilter_graph_get_filter(graph_, "abuffersink@out");
    av_buffersink_set_frame_size(sink_, unsigned(frame_size_));
    in_pts_ = out_pts_ = 0;
}

void AudioMixer::seek(Micros t) {
    pos_ = av_rescale(t, kRate, kSecond);
    build();  // drops whatever amix had queued
}

Micros AudioMixer::position() const { return av_rescale(pos_, kSecond, kRate); }

AudioSource &AudioMixer::source(const Clip &clip) {
    auto it = sources_.find(clip.id);
    if (it != sources_.end())
        return *it->second;
    auto src = std::make_unique<AudioSource>(clip.path);
    AudioSource &ref = *src;
    sources_[clip.id] = std::move(src);
    return ref;
}

void AudioMixer::fill(const Track &track, std::int64_t at, int n, float *out) {
    std::memset(out, 0, sizeof(float) * std::size_t(n) * 2);
    const Micros t0 = av_rescale(at, kSecond, kRate);
    const Micros t1 = av_rescale(at + n, kSecond, kRate);
    for (const auto &c : track.clips) {
        if (c.end() <= t0 || c.start >= t1)
            continue;
        const std::int64_t cs = av_rescale(c.start, kRate, kSecond);
        const std::int64_t ce = av_rescale(c.end(), kRate, kSecond);
        const std::int64_t a = std::max(at, cs);
        const std::int64_t b = std::min(at + n, ce);
        if (b <= a)
            continue;
        const int count = int(b - a);
        scratch_.resize(std::size_t(count) * 2);
        const Micros src_t = c.in + av_rescale(a - cs, kSecond, kRate);
        source(c).read(src_t, count, scratch_.data());
        float *dst = out + (a - at) * 2;
        const float v = float(c.volume);
        for (int i = 0; i < count * 2; ++i)
            dst[i] += scratch_[std::size_t(i)] * v;
    }
}

FramePtr AudioMixer::next() {
    FramePtr out = make_frame();
    for (int guard = 0; guard < 64; ++guard) {
        int ret = av_buffersink_get_frame(sink_, out.get());
        if (ret >= 0) {
            out->pts = out_pts_;
            out_pts_ += out->nb_samples;
            return out;
        }
        if (ret != AVERROR(EAGAIN))
            throw AvError("audio pull", ret);
        // Feed one block to every input.
        for (std::size_t i = 0; i < inputs_.size(); ++i) {
            FramePtr f = make_frame();
            f->nb_samples = kBlock;
            f->format = AV_SAMPLE_FMT_FLT;
            f->sample_rate = kRate;
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &stereo);
            check(av_frame_get_buffer(f.get(), 0), "audio block");
            const Track *t = input_track_[i] ? project_.track(input_track_[i]) : nullptr;
            if (t)
                fill(*t, pos_, kBlock, reinterpret_cast<float *>(f->data[0]));
            else
                std::memset(f->data[0], 0, sizeof(float) * kBlock * 2);
            f->pts = in_pts_;
            check(av_buffersrc_add_frame_flags(inputs_[i], f.get(), 0), "audio push");
        }
        in_pts_ += kBlock;
        pos_ += kBlock;
    }
    throw AvError("audio mixer produced nothing");
}

bool AudioMixer::set_track_volume(int track_id, double volume) {
    for (std::size_t i = 0; i < input_track_.size(); ++i) {
        if (input_track_[i] != track_id)
            continue;
        char name[32], arg[32];
        std::snprintf(name, sizeof name, "volume@v%zu", i);
        std::snprintf(arg, sizeof arg, "%.4f", volume);
        return avfilter_graph_send_command(graph_, name, "volume", arg, nullptr, 0, 0) >= 0;
    }
    return false;
}

}  // namespace lve
