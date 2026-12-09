// SPDX-License-Identifier: GPL-3.0-or-later

#include "loudness.hpp"

#include "audio_mixer.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace lve {

namespace {

const LoudnessTarget kTargets[] = {
    {"ebu", "EBU R128 broadcast (-23 LUFS)", -23, -1},
    {"atsc", "ATSC A/85 broadcast (-24 LKFS)", -24, -2},
    {"podcast", "Podcast / Apple (-16 LUFS)", -16, -1},
    {"youtube", "YouTube / streaming (-14 LUFS)", -14, -1},
};

double meta(AVDictionary *d, const char *key, double fallback) {
    const AVDictionaryEntry *e = av_dict_get(d, key, nullptr, 0);
    if (!e)
        return fallback;
    const double v = std::strtod(e->value, nullptr);
    return std::isfinite(v) ? v : fallback;
}

}  // namespace

const LoudnessTarget *loudness_targets(int &count) {
    count = int(sizeof kTargets / sizeof kTargets[0]);
    return kTargets;
}

const LoudnessTarget *loudness_target_for(double lufs) {
    for (const auto &t : kTargets)
        if (std::fabs(t.lufs - lufs) < 0.01)
            return &t;
    return nullptr;
}

LoudnessMeter::LoudnessMeter(int sample_rate) : rate_(sample_rate) {}

LoudnessMeter::~LoudnessMeter() { avfilter_graph_free(&graph_); }

void LoudnessMeter::build() {
    avfilter_graph_free(&graph_);
    graph_ = avfilter_graph_alloc();
    char desc[400];
    // peak=true: true peak (4x oversampled), as the delivery specs ask.
    std::snprintf(desc, sizeof desc,
                  "abuffer@in=sample_rate=%d:sample_fmt=%s:channel_layout=stereo:time_base=1/%d,"
                  "ebur128=metadata=1:peak=true,abuffersink@out",
                  rate_, av_get_sample_fmt_name(fmt_), rate_);
    AVFilterInOut *ins = nullptr, *outs = nullptr;
    int ret = avfilter_graph_parse_ptr(graph_, desc, &ins, &outs, nullptr);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    if (ret >= 0)
        ret = avfilter_graph_config(graph_, nullptr);
    if (ret < 0) {
        avfilter_graph_free(&graph_);
        return;
    }
    // The filter logs every 100 ms at "info"; keep it quiet.
    for (unsigned i = 0; i < graph_->nb_filters; ++i)
        if (std::string(graph_->filters[i]->filter->name) == "ebur128")
            av_opt_set_int(graph_->filters[i], "verbose", 0, AV_OPT_SEARCH_CHILDREN);
    in_ = avfilter_graph_get_filter(graph_, "abuffer@in");
    out_ = avfilter_graph_get_filter(graph_, "abuffersink@out");
    pts_ = 0;
}

void LoudnessMeter::pull() {
    FramePtr f = make_frame();
    while (av_buffersink_get_frame(out_, f.get()) >= 0) {
        AVDictionary *d = f->metadata;
        last_.valid = true;
        last_.momentary = meta(d, "lavfi.r128.M", last_.momentary);
        last_.short_term = meta(d, "lavfi.r128.S", last_.short_term);
        last_.integrated = meta(d, "lavfi.r128.I", last_.integrated);
        last_.range = meta(d, "lavfi.r128.LRA", last_.range);
        const double tp0 = meta(d, "lavfi.r128.true_peaks_ch0", 0), tp1 = meta(d, "lavfi.r128.true_peaks_ch1", 0);
        const double tp = std::max(tp0, tp1);
        if (tp > 0)
            last_.true_peak = std::max(last_.true_peak, 20.0 * std::log10(tp));
        last_.max_momentary = std::max(last_.max_momentary, last_.momentary);
        last_.max_short_term = std::max(last_.max_short_term, last_.short_term);
        av_frame_unref(f.get());
    }
    // ebur128 reports silence as -70 (or lower); keep -70 as the floor.
    last_.integrated = std::max(-70.0, last_.integrated);
    last_.momentary = std::max(-70.0, last_.momentary);
    last_.short_term = std::max(-70.0, last_.short_term);
}

void LoudnessMeter::feed(const AVFrame *frame) {
    if (!frame || frame->nb_samples <= 0)
        return;
    std::lock_guard<std::mutex> lk(m_);
    if (!graph_ || AVSampleFormat(frame->format) != fmt_) {
        fmt_ = AVSampleFormat(frame->format);
        build();
    }
    if (!graph_)
        return;
    FramePtr c = make_frame();
    if (av_frame_ref(c.get(), frame) < 0)
        return;
    c->pts = pts_;
    c->sample_rate = rate_;
    pts_ += frame->nb_samples;
    if (av_buffersrc_add_frame_flags(in_, c.get(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
        return;
    pull();
}

void LoudnessMeter::feed(const float *stereo, int samples) {
    FramePtr f = make_frame();
    f->nb_samples = samples;
    f->format = AV_SAMPLE_FMT_FLT;
    f->sample_rate = rate_;
    AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
    av_channel_layout_copy(&f->ch_layout, &st);
    if (av_frame_get_buffer(f.get(), 0) < 0)
        return;
    std::memcpy(f->data[0], stereo, sizeof(float) * 2 * std::size_t(samples));
    feed(f.get());
}

Loudness LoudnessMeter::result() const {
    std::lock_guard<std::mutex> lk(m_);
    return last_;
}

void LoudnessMeter::reset() {
    std::lock_guard<std::mutex> lk(m_);
    avfilter_graph_free(&graph_);
    fmt_ = AV_SAMPLE_FMT_NONE;
    last_ = Loudness();
}

Loudness measure_project(const Project &project, Micros start, Micros end, const std::function<bool(double)> &progress,
                         const std::string &post) {
    Loudness none;
    try {
        if (end < 0)
            end = project.duration();
        if (end <= start)
            return none;
        AudioMixer mixer(project, AV_SAMPLE_FMT_FLT, 4800, post);
        mixer.seek(start);
        LoudnessMeter meter(AudioMixer::kRate);
        const std::int64_t total = av_rescale(end - start, AudioMixer::kRate, kSecond);
        std::int64_t done = 0;
        while (done < total) {
            FramePtr f = mixer.next();
            const int n = int(std::min<std::int64_t>(f->nb_samples, total - done));
            f->nb_samples = n;
            meter.feed(f.get());
            done += n;
            if (progress && !progress(double(done) / double(total)))
                return none;
        }
        Loudness l = meter.result();
        l.valid = true;
        return l;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "lunduke-video-editor: loudness: %s\n", e.what());
        return none;
    }
}

std::string loudness_filter(const Loudness &m, double target, double ceiling, double extra) {
    if (!m.valid || m.integrated <= -69.9)
        return {};  // silence: nothing to bring up
    // Never more than +30 dB of make-up gain (a near-silent mix would turn
    // into a wall of noise).
    const double gain = std::clamp(target - m.integrated + extra, -60.0, 30.0);
    if (std::fabs(gain) < 0.05)
        return {};
    char buf[256];
    std::snprintf(buf, sizeof buf, "volume=%.3fdB:precision=double", gain);
    std::string f = buf;
    if (m.true_peak + gain > ceiling - 0.2) {
        // A sample-peak limiter, 0.6 dB under the ceiling to leave room for
        // inter-sample peaks; level=false so it does not make up gain.
        const double lim = std::pow(10.0, (ceiling - 0.6) / 20.0);
        std::snprintf(buf, sizeof buf, ",alimiter=limit=%.5f:attack=5:release=50:level=false:latency=true",
                      std::clamp(lim, 0.0625, 1.0));
        f += buf;
    }
    return f;
}

std::string loudness_summary(const Loudness &l) {
    if (!l.valid)
        return "not measured";
    char buf[160];
    std::snprintf(buf, sizeof buf, "%.1f LUFS \u00b7 %.1f dBTP \u00b7 LRA %.1f LU", l.integrated,
                  l.true_peak < -143 ? -144.0 : l.true_peak, l.range);
    std::string s = buf;
    // Real minus signs.
    std::string out;
    for (char c : s)
        out += c == '-' ? std::string("\u2212") : std::string(1, c);
    return out;
}

}  // namespace lve
