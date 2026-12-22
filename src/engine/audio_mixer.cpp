// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_mixer.hpp"
#include "nested.hpp"

#include "effects.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace lve {

namespace {

constexpr int kBlock = 1024;

std::int64_t samples(Micros t) { return av_rescale(t, AudioMixer::kRate, kSecond); }

void shelf(double f0, double gain_db, bool high, double &b0, double &b1, double &b2, double &a1, double &a2) {
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w0 = 2 * M_PI * f0 / AudioMixer::kRate;
    const double cs = std::cos(w0), sn = std::sin(w0);
    const double alpha = sn / 2 * std::sqrt(2.0);  // S = 1
    const double sa = 2 * std::sqrt(A) * alpha;
    double a0;
    if (!high) {
        b0 = A * ((A + 1) - (A - 1) * cs + sa);
        b1 = 2 * A * ((A - 1) - (A + 1) * cs);
        b2 = A * ((A + 1) - (A - 1) * cs - sa);
        a0 = (A + 1) + (A - 1) * cs + sa;
        a1 = -2 * ((A - 1) + (A + 1) * cs);
        a2 = (A + 1) + (A - 1) * cs - sa;
    } else {
        b0 = A * ((A + 1) + (A - 1) * cs + sa);
        b1 = -2 * A * ((A - 1) + (A + 1) * cs);
        b2 = A * ((A + 1) + (A - 1) * cs - sa);
        a0 = (A + 1) - (A - 1) * cs + sa;
        a1 = 2 * ((A - 1) - (A + 1) * cs);
        a2 = (A + 1) - (A - 1) * cs - sa;
    }
    b0 /= a0;
    b1 /= a0;
    b2 /= a0;
    a1 /= a0;
    a2 /= a0;
}

void peaking(double f0, double gain_db, double q, double &b0, double &b1, double &b2, double &a1, double &a2) {
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w0 = 2 * M_PI * f0 / AudioMixer::kRate;
    const double alpha = std::sin(w0) / (2 * q);
    const double a0 = 1 + alpha / A;
    b0 = (1 + alpha * A) / a0;
    b1 = -2 * std::cos(w0) / a0;
    b2 = (1 - alpha * A) / a0;
    a1 = b1;
    a2 = (1 - alpha / A) / a0;
}

}  // namespace

float AudioMixer::Biquad::run(float x, int ch) {
    const double y = b0 * x + z1[ch];
    z1[ch] = b1 * x - a1 * y + z2[ch];
    z2[ch] = b2 * x - a2 * y;
    return float(y);
}

bool AudioMixer::needs_graph() const {
    if (const char *g = std::getenv("LVE_AUDIO_GRAPH"); g && *g == '1')
        return true;
    if (!post_.empty())
        return true;
    return out_format_ != AV_SAMPLE_FMT_FLT && out_format_ != AV_SAMPLE_FMT_FLTP;
}

AudioMixer::AudioMixer(const Project &project, AVSampleFormat out_format, int frame_size, const std::string &post)
    : project_(project), out_format_(out_format), frame_size_(frame_size), post_(post) {
    peaks_[0] = peaks_[1] = 0.f;
    build();
}

AudioMixer::~AudioMixer() { avfilter_graph_free(&graph_); }

std::string AudioMixer::track_signature() const {
    std::string s;
    for (const auto &t : project_.tracks)
        if (t.kind == TrackKind::Audio)
            s += std::to_string(t.id) + ",";
    return s;
}

void AudioMixer::build() {
    avfilter_graph_free(&graph_);
    inputs_.clear();
    input_track_.clear();
    track_ids_.clear();
    signature_ = track_signature();
    direct_ = !needs_graph();
    if (direct_) {
        for (const auto &t : project_.tracks)
            if (t.kind == TrackKind::Audio)
                track_ids_.push_back(t.id);
        if (track_ids_.empty())
            track_ids_.push_back(0);
        track_bufs_.assign(track_ids_.size(), std::vector<float>(std::size_t(kBlock) * 2, 0.f));
        mix_.assign(std::size_t(std::max(frame_size_, kBlock)) * 2, 0.f);
        in_pts_ = out_pts_ = 0;
        return;
    }
    graph_ = avfilter_graph_alloc();

    std::vector<const Track *> tracks;
    for (const auto &t : project_.tracks)
        if (t.kind == TrackKind::Audio)
            tracks.push_back(&t);

    std::string desc;
    char buf[256];
    const std::size_t n = std::max<std::size_t>(1, tracks.size());
    for (std::size_t i = 0; i < n; ++i) {
        const double v = i < tracks.size() && project_.audible(*tracks[i]) ? tracks[i]->volume : 0.0;
        std::snprintf(buf, sizeof buf,
                      "abuffer@a%zu=sample_rate=%d:sample_fmt=flt:channel_layout=stereo:time_base=1/%d,"
                      "volume@v%zu=volume=%.4f:precision=float[m%zu];",
                      i, kRate, kRate, i, v, i);
        desc += buf;
    }
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(buf, sizeof buf, "[m%zu]", i);
        desc += buf;
    }
    std::snprintf(buf, sizeof buf, "amix=inputs=%zu:normalize=0:duration=longest:dropout_transition=0,", n);
    desc += buf;
    if (!post_.empty())
        desc += post_ + ",";
    std::snprintf(buf, sizeof buf, "aformat=sample_fmts=%s:sample_rates=%d:channel_layouts=stereo,abuffersink@out",
                  av_get_sample_fmt_name(out_format_), kRate);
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
    pos_ = samples(std::max<Micros>(0, t));
    states_.clear();
    clip_cursor_.clear();
    duck_env_ = 1.0;
    voice_hold_ = 0.0;
    evict_sources(t);
    if (!direct_)
        build();  // drops whatever amix had queued
}

void AudioMixer::project_changed() {
    failed_.clear();  // a relinked file gets another try
    if (track_signature() != signature_) {
        build();
        return;
    }
    if (direct_)
        return;
    for (std::size_t i = 0; i < input_track_.size(); ++i) {
        const Track *t = project_.track(input_track_[i]);
        if (t)
            set_track_volume(t->id, project_.audible(*t) ? t->volume : 0.0);
    }
}

void AudioMixer::evict_sources(Micros t) {
    const Micros w = keep_window_;
    for (auto it = sources_.begin(); it != sources_.end();) {
        const Clip *c = project_.clip(it->first);
        if (c && c->start - w <= t && t <= c->end() + w)
            ++it;
        else
            it = sources_.erase(it);
    }
    for (auto it = states_.begin(); it != states_.end();) {
        const Clip *c = project_.clip(it->first);
        if (c && c->start - w <= t && t <= c->end() + w)
            ++it;
        else
            it = states_.erase(it);
    }
}

Micros AudioMixer::position() const { return av_rescale(pos_, kSecond, kRate); }

SampleSource &AudioMixer::source(const Clip &clip) {
    // FW8: a nested sequence's own mix, kept while the sequence is the same.
    const std::string key =
        is_sequence_path(clip.path) ? clip.path + "|" + nested_sigs_.get(project_, sequence_of(clip.path)) : clip.path;
    auto it = sources_.find(clip.id);
    if (it != sources_.end() && it->second.first == key)
        return *it->second.second;
    std::unique_ptr<SampleSource> src;
    if (const int seq = sequence_of(clip.path))
        src = std::make_unique<NestedAudio>(project_, seq);
    else
        src = std::make_unique<AudioSource>(clip.path);
    SampleSource &ref = *src;
    sources_[clip.id] = {key, std::move(src)};
    return ref;
}

// The atempo chain for a speed (each atempo takes 0.5 to 100).
static std::string tempo_chain(double speed) {
    char buf[160];
    if (std::getenv("LVE_ATEMPO") == nullptr) {
        // Rubber Band keeps the time map exact (it is on the image as part
        // of libavfilter's dependencies); atempo's WSOLA wanders by up to
        // ~15 ms around the true position.
        // Slowing down: "mixed" keeps a stretched tone's tail from smearing
        // late; speeding up: "crisp" keeps onsets in place.
        std::snprintf(buf, sizeof buf, "rubberband=tempo=%.6f:transients=%s:detector=compound:window=standard,", speed,
                      speed < 1.0 ? "mixed" : "crisp");
        return buf;
    }
    std::string f;
    double rest = speed;
    while (rest < 0.5 - 1e-9) {
        f += "atempo=0.5,";
        rest /= 0.5;
    }
    std::snprintf(buf, sizeof buf, "atempo=%.6f,", rest);
    f += buf;
    return f;
}

// atempo (WSOLA) puts sound out a little early: its overlap-add window
// reaches back before the sample it is centred on, by an amount that
// depends on the speed (10-30 ms). Measured once per speed by putting a
// short burst through the same chain and finding where its energy lands
// (FW10); the mixer then delays the stretched sound by that much.
std::int64_t AudioMixer::tempo_lag(double speed) {
    static std::mutex m;
    static std::map<long long, std::int64_t> cache;
    const long long key = std::llround(speed * 1e6);
    {
        std::lock_guard<std::mutex> lk(m);
        if (auto it = cache.find(key); it != cache.end())
            return it->second;
    }
    std::int64_t lag = 0;
    AVFilterGraph *g = avfilter_graph_alloc();
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "abuffer@in=sample_rate=%d:sample_fmt=flt:channel_layout=stereo:time_base=1/%d,"
                  "%saformat=sample_fmts=flt,abuffersink@out",
                  kRate, kRate, tempo_chain(speed).c_str());
    AVFilterInOut *ins = nullptr, *outs = nullptr;
    int ret = avfilter_graph_parse_ptr(g, buf, &ins, &outs, nullptr);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    if (ret >= 0)
        ret = avfilter_graph_config(g, nullptr);
    if (ret >= 0) {
        AVFilterContext *in = avfilter_graph_get_filter(g, "abuffer@in");
        AVFilterContext *outc = avfilter_graph_get_filter(g, "abuffersink@out");
        // 1 s of input with a 1 ms Hann-shaped 1 kHz burst centred at 0.5 s.
        const int total = kRate, centre = kRate / 2, half = 24;
        std::vector<float> y;
        FramePtr got = make_frame();
        for (int pos = 0; pos < total + 4 * kBlock; pos += kBlock) {
            FramePtr f = make_frame();
            f->nb_samples = kBlock;
            f->format = AV_SAMPLE_FMT_FLT;
            f->sample_rate = kRate;
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &stereo);
            if (av_frame_get_buffer(f.get(), 0) < 0)
                break;
            float *d = reinterpret_cast<float *>(f->data[0]);
            for (int i = 0; i < kBlock; ++i) {
                const int n = pos + i;
                float v = 0;
                if (std::abs(n - centre) < half) {
                    const double w = 0.5 + 0.5 * std::cos(M_PI * (n - centre) / half);
                    v = float(0.5 * w * std::sin(2 * M_PI * 1000.0 * n / kRate));
                }
                d[2 * i] = d[2 * i + 1] = v;
            }
            f->pts = pos;
            if (av_buffersrc_add_frame_flags(in, f.get(), 0) < 0)
                break;
            while (av_buffersink_get_frame(outc, got.get()) >= 0) {
                const float *o = reinterpret_cast<const float *>(got->data[0]);
                for (int i = 0; i < got->nb_samples; ++i)
                    y.push_back(o[2 * i]);
                av_frame_unref(got.get());
            }
        }
        double e = 0, w = 0;
        for (std::size_t i = 0; i < y.size(); ++i) {
            const double v = double(y[i]) * y[i];
            e += v * double(i);
            w += v;
        }
        if (w > 1e-9)
            lag = std::llround(double(centre) / speed - e / w);
        lag = std::clamp<std::int64_t>(lag, -kRate / 5, kRate / 5);
    }
    avfilter_graph_free(&g);
    std::lock_guard<std::mutex> lk(m);
    cache[key] = lag;
    return lag;
}

void AudioMixer::read_clip(const Clip &c, std::int64_t off, int n, float *out) {
    auto &slot = states_[c.id];
    if (!slot)
        slot = std::make_unique<ClipState>();
    ClipState &st = *slot;
    const Effect *eq = c.effect("eq");
    const Effect *dn = c.effect("denoise");
    const Effect *cp = c.effect("compress");
    const bool compress = cp && cp->enabled;
    const bool tempo = c.speed != 1.0;
    // Source sample for timeline offset `off`.
    const std::int64_t src = samples(c.in) + (tempo ? std::int64_t(std::llround(double(off) * c.speed)) : off);
    std::string key;
    char buf[512];
    if (tempo) {
        std::snprintf(buf, sizeof buf, "sp%.6f;", c.speed);
        key += buf;
    }
    if (eq) {
        std::snprintf(buf, sizeof buf, "eq%.3f/%.3f/%.3f;", effect_value(*eq, "bass"), effect_value(*eq, "mid"),
                      effect_value(*eq, "treble"));
        key += buf;
    }
    if (dn) {
        std::snprintf(buf, sizeof buf, "dn%.2f;", effect_value(*dn, "amount"));
        key += buf;
    }
    if (compress) {
        std::snprintf(buf, sizeof buf, "cp%.2f/%.2f/%.2f/%.0f;", effect_value(*cp, "threshold"), effect_value(*cp, "ratio"),
                      effect_value(*cp, "makeup"), effect_value(*cp, "limit"));
        key += buf;
    }
    const bool changed = key != st.fx_key;
    if (changed) {
        st.fx_key = key;
        st.eq_on = eq != nullptr;
        if (eq) {
            auto &b = st.eq;
            shelf(120, effect_value(*eq, "bass"), false, b[0].b0, b[0].b1, b[0].b2, b[0].a1, b[0].a2);
            peaking(1000, effect_value(*eq, "mid"), 0.8, b[1].b0, b[1].b1, b[1].b2, b[1].a1, b[1].a2);
            shelf(8000, effect_value(*eq, "treble"), true, b[2].b0, b[2].b1, b[2].b2, b[2].a1, b[2].a2);
        }
        avfilter_graph_free(&st.dn);
        st.dn_in = st.dn_out = nullptr;
        st.next_src = INT64_MIN;  // restart the filters cleanly
        st.next_off = INT64_MIN;
    }
    const bool continuous = tempo ? off == st.next_off : src == st.next_src;
    if (!continuous) {
        for (auto &b : st.eq)
            b.z1[0] = b.z1[1] = b.z2[0] = b.z2[1] = 0;
    }

    // Noise reduction and speed run through a small graph per clip, fed
    // from the source in order. A jump (seek) rebuilds it, starting a little
    // early so the filters have settled by the first sample we keep.
    if (dn || tempo || compress) {
        if (!continuous || !st.dn) {
            avfilter_graph_free(&st.dn);
            st.dn = avfilter_graph_alloc();
            std::string chain;
            if (dn) {
                std::snprintf(buf, sizeof buf, "afftdn=nr=%.2f:nf=-40,", effect_value(*dn, "amount"));
                chain += buf;
            }
            if (compress) {
                const double thr = std::pow(10.0, effect_value(*cp, "threshold") / 20.0);
                const double ratio = std::max(1.0, effect_value(*cp, "ratio"));
                const double makeup = std::pow(10.0, effect_value(*cp, "makeup") / 20.0);
                std::snprintf(buf, sizeof buf, "acompressor=threshold=%.5f:ratio=%.2f:makeup=%.3f:attack=20:release=180,",
                              std::clamp(thr, 0.000976, 1.0), ratio, std::clamp(makeup, 1.0, 8.0));
                chain += buf;
                if (effect_value(*cp, "limit") >= 0.5)
                    chain += "alimiter=limit=0.89:attack=5:release=50,";
            }
            if (tempo)
                chain += tempo_chain(c.speed);
            std::snprintf(buf, sizeof buf,
                          "abuffer@in=sample_rate=%d:sample_fmt=flt:channel_layout=stereo:time_base=1/%d,"
                          "%saformat=sample_fmts=flt,abuffersink@out",
                          kRate, kRate, chain.c_str());
            AVFilterInOut *ins = nullptr, *outs = nullptr;
            int ret = avfilter_graph_parse_ptr(st.dn, buf, &ins, &outs, nullptr);
            avfilter_inout_free(&ins);
            avfilter_inout_free(&outs);
            if (ret >= 0)
                ret = avfilter_graph_config(st.dn, nullptr);
            if (ret < 0) {
                avfilter_graph_free(&st.dn);
            } else {
                st.dn_in = avfilter_graph_get_filter(st.dn, "abuffer@in");
                st.dn_out = avfilter_graph_get_filter(st.dn, "abuffersink@out");
            }
            // Pre-roll: 4096 output samples' worth of earlier source (as much
            // as there is before the clip's own start in the file).
            const std::int64_t want = tempo ? std::int64_t(std::llround(4096 * c.speed)) : 0;
            const std::int64_t pre = std::min<std::int64_t>(want, std::max<std::int64_t>(0, src));
            st.dn_fed = src - pre;
            st.drop = tempo ? std::int64_t(std::llround(double(pre) / c.speed)) - tempo_lag(c.speed) : 0;
            st.dn_pts = 0;
            st.dn_fifo.clear();
            if (st.drop < 0) {
                // Not enough earlier sound to drop: start with that much
                // silence instead, so the stretched sound is not early.
                st.dn_fifo.assign(std::size_t(-st.drop) * 2, 0.f);
                st.drop = 0;
            }
        }
    }
    if ((dn || tempo || compress) && st.dn) {
        SampleSource &as = source(c);
        FramePtr got = make_frame();
        for (int guard = 0; st.dn_fifo.size() / 2 < std::size_t(n) && guard < 400; ++guard) {
            FramePtr f = make_frame();
            f->nb_samples = kBlock;
            f->format = AV_SAMPLE_FMT_FLT;
            f->sample_rate = kRate;
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &stereo);
            check(av_frame_get_buffer(f.get(), 0), "denoise block");
            as.read_samples(st.dn_fed, kBlock, reinterpret_cast<float *>(f->data[0]));
            f->pts = st.dn_pts;
            st.dn_pts += kBlock;
            st.dn_fed += kBlock;
            check(av_buffersrc_add_frame_flags(st.dn_in, f.get(), 0), "denoise push");
            while (av_buffersink_get_frame(st.dn_out, got.get()) >= 0) {
                const float *d = reinterpret_cast<const float *>(got->data[0]);
                std::int64_t k = std::min<std::int64_t>(st.drop, got->nb_samples);
                st.drop -= k;
                st.dn_fifo.insert(st.dn_fifo.end(), d + 2 * k, d + std::size_t(got->nb_samples) * 2);
                av_frame_unref(got.get());
            }
        }
        const std::size_t have = std::min(st.dn_fifo.size(), std::size_t(n) * 2);
        std::memcpy(out, st.dn_fifo.data(), have * sizeof(float));
        std::memset(out + have, 0, (std::size_t(n) * 2 - have) * sizeof(float));
        st.dn_fifo.erase(st.dn_fifo.begin(), st.dn_fifo.begin() + std::ptrdiff_t(have));
    } else {
        source(c).read_samples(src, n, out);
    }
    if (st.eq_on) {
        for (int i = 0; i < n; ++i)
            for (int ch = 0; ch < 2; ++ch) {
                float x = out[2 * i + ch];
                for (auto &b : st.eq)
                    x = b.run(x, ch);
                out[2 * i + ch] = x;
            }
    }
    st.next_src = src + n;
    st.next_off = off + n;
}

namespace {

void accum_gain(float *dst, const float *src, int n, float gl, float gr) {
    int i = 0;
#if defined(__SSE2__)
    const __m128 pan = _mm_set_ps(gr, gl, gr, gl);
    for (; i + 2 <= n; i += 2) {
        __m128 s = _mm_loadu_ps(src + 2 * i);
        __m128 d = _mm_loadu_ps(dst + 2 * i);
        _mm_storeu_ps(dst + 2 * i, _mm_add_ps(d, _mm_mul_ps(s, pan)));
    }
#endif
    for (; i < n; ++i) {
        dst[2 * i] += src[2 * i] * gl;
        dst[2 * i + 1] += src[2 * i + 1] * gr;
    }
}

}  // namespace

void AudioMixer::fill(const Track &track, std::int64_t at, int n, float *out) {
    std::memset(out, 0, sizeof(float) * std::size_t(n) * 2);
    const Micros frame = project_.frame_time(1);
    std::size_t j0 = 0;
    if (!track.clips.empty()) {
        std::size_t &cur = clip_cursor_[track.id];
        if (cur >= track.clips.size())
            cur = 0;
        while (cur > 0 && samples(track.clips[cur].start) > at)
            --cur;
        while (cur + 1 < track.clips.size() && samples(track.clips[cur].end()) + samples(kSecond) < at)
            ++cur;
        j0 = cur > 0 ? cur - 1 : 0;  // previous clip may still tail-crossfade
    }
    for (std::size_t j = j0; j < track.clips.size(); ++j) {
        const Clip &c = track.clips[j];
        if (samples(c.start) > at + n + samples(kSecond))
            break;
        const std::int64_t cs = samples(c.start);
        const std::int64_t ce = samples(c.end());
        // Crossfade out under the next clip: keep playing past the out point
        // (fading out where the media ends, if it ends first). A transition
        // played before the cut (Project::transition_lead) fades this clip
        // out over its last moments instead.
        std::int64_t tail = 0, tail_fade = 0, early_out = 0;
        if (j + 1 < track.clips.size()) {
            const Clip &k = track.clips[j + 1];
            if (k.transition > 0 && std::llabs(k.start - c.end()) <= frame) {
                if (const Micros lead = project_.transition_lead(k)) {
                    early_out = samples(lead);
                } else {
                    tail = tail_fade = samples(k.transition);
                    const Micros media = Project::tail_media(c);
                    if (media >= 0) {
                        const std::int64_t have =
                            samples(c.speed == 1.0 ? media : Micros(std::llround(double(media) / c.speed)));
                        tail_fade = std::max<std::int64_t>(1, std::min(tail, have));
                    }
                }
            }
        }
        // This clip's own transition in, started before its cut.
        std::int64_t lead = 0;
        if (c.transition > 0 && j > 0 && project_.previous_adjacent(c.id))
            lead = samples(project_.transition_lead(c));
        const std::int64_t a = std::max(at, cs - lead);
        const std::int64_t b = std::min(at + n, ce + tail);
        if (b <= a)
            continue;
        if (auto f = failed_.find(c.id); f != failed_.end() && f->second == c.path)
            continue;
        const int count = int(b - a);
        scratch_.resize(std::size_t(count) * 2);
        try {
            read_clip(c, a - cs, count, scratch_.data());
        } catch (const std::exception &) {
            failed_[c.id] = c.path;  // offline or unreadable: silence
            continue;
        }
        // Incoming crossfade.
        std::int64_t xin = 0;
        if (c.transition > 0 && j > 0 && project_.previous_adjacent(c.id))
            xin = samples(c.transition);
        const double db = std::pow(10.0, audio_gain_db(c) / 20.0);
        const double base = c.volume * db;
        const bool keyed = c.has_keys("volume");
        const bool has_fade = c.effect("afade") != nullptr;
        const double pan = std::clamp(c.pan, -1.0, 1.0);
        const double pan_l = pan > 0 ? 1.0 - pan : 1.0;
        const double pan_r = pan < 0 ? 1.0 + pan : 1.0;
        const Effect *dk = c.effect("duck");
        const bool clip_duck = dk && dk->enabled;
        ClipState &cst = *states_[c.id];
        if (clip_duck) {
            const double amount = effect_value(*dk, "amount");
            const double attack = effect_value(*dk, "attack");
            const double release = effect_value(*dk, "release");
            const bool active = voice_hold_ > 0.02;
            const double target = active ? std::pow(10.0, -std::max(0.0, amount) / 20.0) : 1.0;
            const double tau = target < cst.duck_env ? std::max(0.005, attack) : std::max(0.02, release);
            const double coeff = 1.0 - std::exp(-double(count) / (tau * kRate));
            cst.duck_env += (target - cst.duck_env) * coeff;
        } else {
            cst.duck_env = 1.0;
        }
        float *dst = out + (a - at) * 2;
        double kg = base;  // volume keyframes, looked up every 32 samples
        const bool simple = !keyed && !clip_duck && !has_fade && tail_fade == 0 && early_out == 0 && xin == 0;
        if (simple) {
            accum_gain(dst, scratch_.data(), count, float(base * pan_l), float(base * pan_r));
            continue;
        }
        int i = 0;
        while (i < count) {
            const std::int64_t s = a + i;
            if (keyed)
                kg = std::max(0.0, c.key_value("volume", c.start + av_rescale(s - cs, kSecond, kRate), c.volume)) * db;
            double g = kg;
            if (clip_duck)
                g *= cst.duck_env;
            if (s >= ce) {
                g *= std::max(0.0, 1.0 - double(s - ce) / double(std::max<std::int64_t>(1, tail_fade)));
            } else if (has_fade && s >= cs) {
                g *= audio_fade_gain(c, av_rescale(s - cs, kSecond, kRate));
            }
            if (early_out > 0 && s >= ce - early_out)
                g *= double(ce - s) / double(early_out);
            if (xin > 0 && s - (cs - lead) < xin)
                g *= double(s - (cs - lead)) / double(xin);
            // Constant-gain run: fades and keys change slowly, so a short
            // span stays branch-free in the inner mix.
            int run = 1;
            if (!keyed && !has_fade && s < ce && !(early_out > 0 && s >= ce - early_out) &&
                !(xin > 0 && s - (cs - lead) < xin)) {
                const std::int64_t body_end = (early_out > 0) ? (ce - early_out) : ce;
                run = int(std::min<std::int64_t>(count - i, std::max<std::int64_t>(1, body_end - s)));
            } else if (keyed) {
                run = std::min(count - i, 32 - (i & 31));
            }
            if (run <= 1 || s >= ce || (has_fade && s >= cs) || (xin > 0 && s - (cs - lead) < xin) ||
                (early_out > 0 && s >= ce - early_out)) {
                dst[2 * i] += float(scratch_[std::size_t(2 * i)] * g * pan_l);
                dst[2 * i + 1] += float(scratch_[std::size_t(2 * i + 1)] * g * pan_r);
                ++i;
            } else {
                accum_gain(dst + 2 * i, scratch_.data() + 2 * i, run, float(g * pan_l), float(g * pan_r));
                i += run;
            }
        }
    }
}

void AudioMixer::apply_peaks(const float *interleaved, int n) {
    float pk[2] = {0, 0};
    for (int i = 0; i < n; ++i)
        for (int ch = 0; ch < 2; ++ch)
            pk[ch] = std::max(pk[ch], std::fabs(interleaved[2 * i + ch]));
    peaks_[0] = pk[0];
    peaks_[1] = pk[1];
}

void AudioMixer::mix_block(float *dst, int n) {
    std::memset(dst, 0, sizeof(float) * std::size_t(n) * 2);
    if (track_bufs_.size() != track_ids_.size())
        track_bufs_.assign(track_ids_.size(), std::vector<float>());
    double voice_peak = 0;
    bool any_voice = false, any_duck = false;
    for (const auto &tr : project_.tracks) {
        if (tr.kind != TrackKind::Audio)
            continue;
        any_voice |= tr.voice;
        any_duck |= tr.duck;
        for (const auto &cl : tr.clips)
            any_duck |= cl.effect("duck") && cl.effect("duck")->enabled;
    }
    for (std::size_t i = 0; i < track_ids_.size(); ++i) {
        track_bufs_[i].resize(std::size_t(n) * 2);
        const Track *t = track_ids_[i] ? project_.track(track_ids_[i]) : nullptr;
        if (t)
            fill(*t, pos_, n, track_bufs_[i].data());
        else
            std::memset(track_bufs_[i].data(), 0, sizeof(float) * std::size_t(n) * 2);
        if (t && !t->muted && (t->voice || (!any_voice && !t->duck))) {
            if (t->voice || any_duck) {
                for (float s : track_bufs_[i])
                    voice_peak = std::max(voice_peak, double(std::fabs(s)));
            }
        }
    }
    if (any_duck) {
        const bool active = voice_peak > 0.02;
        voice_hold_ = active ? voice_peak : voice_hold_ * 0.92;
        double amount = 12, attack = 0.04, release = 0.28;
        for (const auto &tr : project_.tracks) {
            if (tr.kind == TrackKind::Audio && tr.duck) {
                amount = tr.duck_amount;
                attack = tr.duck_attack;
                release = tr.duck_release;
            }
        }
        const double target = (active || voice_hold_ > 0.02) ? std::pow(10.0, -std::max(0.0, amount) / 20.0) : 1.0;
        const double tau = target < duck_env_ ? std::max(0.005, attack) : std::max(0.02, release);
        const double coeff = 1.0 - std::exp(-double(n) / (tau * kRate));
        duck_env_ += (target - duck_env_) * coeff;
        for (std::size_t i = 0; i < track_ids_.size(); ++i) {
            const Track *t = track_ids_[i] ? project_.track(track_ids_[i]) : nullptr;
            if (t && t->duck) {
                for (float &s : track_bufs_[i])
                    s = float(s * duck_env_);
            }
        }
    } else {
        duck_env_ = 1.0;
    }
    for (std::size_t i = 0; i < track_ids_.size(); ++i) {
        const Track *t = track_ids_[i] ? project_.track(track_ids_[i]) : nullptr;
        const float vol = t && project_.audible(*t) ? float(t->volume) : 0.f;
        if (vol == 0.f)
            continue;
        accum_gain(dst, track_bufs_[i].data(), n, vol, vol);
    }
}

FramePtr AudioMixer::next_direct() {
    const int n = std::max(1, frame_size_);
    mix_.resize(std::size_t(n) * 2);
    mix_block(mix_.data(), n);
    FramePtr out = make_frame();
    out->nb_samples = n;
    out->format = out_format_;
    out->sample_rate = kRate;
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    av_channel_layout_copy(&out->ch_layout, &stereo);
    check(av_frame_get_buffer(out.get(), 0), "audio mix");
    if (out_format_ == AV_SAMPLE_FMT_FLT) {
        std::memcpy(out->data[0], mix_.data(), sizeof(float) * std::size_t(n) * 2);
    } else {
        float *l = reinterpret_cast<float *>(out->extended_data[0]);
        float *r = reinterpret_cast<float *>(out->extended_data[1]);
        for (int i = 0; i < n; ++i) {
            l[i] = mix_[std::size_t(2 * i)];
            r[i] = mix_[std::size_t(2 * i + 1)];
        }
    }
    out->pts = out_pts_;
    out_pts_ += n;
    pos_ += n;
    apply_peaks(mix_.data(), n);
    evict_sources(position());
    return out;
}

FramePtr AudioMixer::next_graph() {
    FramePtr out = make_frame();
    for (int guard = 0; guard < 2000; ++guard) {
        int ret = av_buffersink_get_frame(sink_, out.get());
        if (ret >= 0) {
            out->pts = out_pts_;
            out_pts_ += out->nb_samples;
            float pk[2] = {0, 0};
            const AVSampleFormat f = AVSampleFormat(out->format);
            if (f == AV_SAMPLE_FMT_FLT) {
                const float *d = reinterpret_cast<const float *>(out->data[0]);
                for (int i = 0; i < out->nb_samples; ++i)
                    for (int ch = 0; ch < 2; ++ch)
                        pk[ch] = std::max(pk[ch], std::fabs(d[2 * i + ch]));
            } else if (f == AV_SAMPLE_FMT_FLTP) {
                for (int ch = 0; ch < 2; ++ch) {
                    const float *d = reinterpret_cast<const float *>(out->extended_data[ch]);
                    for (int i = 0; i < out->nb_samples; ++i)
                        pk[ch] = std::max(pk[ch], std::fabs(d[i]));
                }
            }
            peaks_[0] = pk[0];
            peaks_[1] = pk[1];
            evict_sources(position());
            return out;
        }
        if (ret != AVERROR(EAGAIN))
            throw AvError("audio pull", ret);
        // Fill every track, measure dialogue, then duck beds before the mix.
        if (track_bufs_.size() != inputs_.size())
            track_bufs_.assign(inputs_.size(), std::vector<float>(std::size_t(kBlock) * 2, 0.f));
        auto &blocks = track_bufs_;
        for (auto &b : blocks)
            b.resize(std::size_t(kBlock) * 2);
        double voice_peak = 0;
        bool any_voice = false, any_duck = false;
        for (const auto &tr : project_.tracks) {
            if (tr.kind != TrackKind::Audio)
                continue;
            any_voice |= tr.voice;
            any_duck |= tr.duck;
            for (const auto &cl : tr.clips)
                any_duck |= cl.effect("duck") && cl.effect("duck")->enabled;
        }
        for (std::size_t i = 0; i < inputs_.size(); ++i) {
            const Track *t = input_track_[i] ? project_.track(input_track_[i]) : nullptr;
            if (t)
                fill(*t, pos_, kBlock, blocks[i].data());
            // Sidechain follows unmuted dialogue even when another track is
            // soloed, so soloing the music bed still lets you hear ducking.
            // A muted dialogue track does not trigger dips.
            if (t && !t->muted && (t->voice || (!any_voice && !t->duck))) {
                if (t->voice || any_duck) {
                    for (float s : blocks[i])
                        voice_peak = std::max(voice_peak, double(std::fabs(s)));
                }
            }
        }
        if (any_duck) {
            const bool active = voice_peak > 0.02;
            voice_hold_ = active ? voice_peak : voice_hold_ * 0.92;
            double amount = 12, attack = 0.04, release = 0.28;
            for (const auto &tr : project_.tracks) {
                if (tr.kind == TrackKind::Audio && tr.duck) {
                    amount = tr.duck_amount;
                    attack = tr.duck_attack;
                    release = tr.duck_release;
                }
            }
            const double target = (active || voice_hold_ > 0.02) ? std::pow(10.0, -std::max(0.0, amount) / 20.0) : 1.0;
            const double tau = target < duck_env_ ? std::max(0.005, attack) : std::max(0.02, release);
            const double coeff = 1.0 - std::exp(-double(kBlock) / (tau * kRate));
            duck_env_ += (target - duck_env_) * coeff;
            for (std::size_t i = 0; i < inputs_.size(); ++i) {
                const Track *t = input_track_[i] ? project_.track(input_track_[i]) : nullptr;
                if (t && t->duck) {
                    for (float &s : blocks[i])
                        s = float(s * duck_env_);
                }
            }
        } else {
            duck_env_ = 1.0;
        }
        for (std::size_t i = 0; i < inputs_.size(); ++i) {
            FramePtr f = make_frame();
            f->nb_samples = kBlock;
            f->format = AV_SAMPLE_FMT_FLT;
            f->sample_rate = kRate;
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &stereo);
            check(av_frame_get_buffer(f.get(), 0), "audio block");
            std::memcpy(f->data[0], blocks[i].data(), sizeof(float) * kBlock * 2);
            f->pts = in_pts_;
            check(av_buffersrc_add_frame_flags(inputs_[i], f.get(), 0), "audio push");
        }
        in_pts_ += kBlock;
        pos_ += kBlock;
    }
    throw AvError("audio mixer produced nothing");
}

FramePtr AudioMixer::next() { return direct_ ? next_direct() : next_graph(); }

void AudioMixer::read_samples(std::int64_t sample, int n, float *out) {
    if (n <= 0 || !out)
        return;
    std::memset(out, 0, sizeof(float) * std::size_t(n) * 2);
    if (sample != pos_)
        seek(av_rescale(sample, kSecond, kRate));
    int got = 0;
    std::vector<float> hold;
    while (got < n) {
        FramePtr f = next();
        if (!f || f->nb_samples <= 0)
            break;
        const int take = std::min(n - got, f->nb_samples);
        if (f->format == AV_SAMPLE_FMT_FLT) {
            std::memcpy(out + got * 2, f->data[0], sizeof(float) * std::size_t(take) * 2);
        } else if (f->format == AV_SAMPLE_FMT_FLTP) {
            const float *l = reinterpret_cast<const float *>(f->extended_data[0]);
            const float *r = reinterpret_cast<const float *>(f->extended_data[1]);
            for (int i = 0; i < take; ++i) {
                out[2 * (got + i)] = l[i];
                out[2 * (got + i) + 1] = r[i];
            }
        }
        got += take;
    }
}

bool AudioMixer::set_track_volume(int track_id, double volume) {
    if (direct_)
        return project_.track(track_id) != nullptr;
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
