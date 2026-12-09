// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_sync.hpp"

#include "media.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <memory>
#include <vector>

namespace lve {

namespace {

constexpr int kEnvRate = 1000;                       // envelope points per second
constexpr int kBlock = AudioSource::kRate / kEnvRate;  // 48 samples per point
constexpr int kFineDiv = 6;                          // 48 kHz / 6 = 8 kHz for the refinement
constexpr Micros kMaxCamera = 5 * 60 * kSecond;
constexpr Micros kMaxRecorder = 60 * 60 * kSecond;

bool cancelled(const std::atomic<bool> *c) { return c && c->load(); }

// Mean square per 1 ms block, mono, from `len` of `path` at `from`. With
// fine, also the 8 kHz mono signal. False when cancelled.
bool decode(const std::string &path, Micros from, Micros len, std::vector<float> &energy, std::vector<float> *fine,
            const std::function<void(double)> &progress, double p0, double p1, const std::atomic<bool> *cancel) {
    AudioSource src(path);
    const std::int64_t first = from * AudioSource::kRate / kSecond;
    const std::int64_t total = len * AudioSource::kRate / kSecond;
    const int chunk = AudioSource::kRate;  // one second
    std::vector<float> buf(std::size_t(chunk) * 2);
    energy.clear();
    energy.reserve(std::size_t(total / kBlock + 1));
    if (fine) {
        fine->clear();
        fine->reserve(std::size_t(total / kFineDiv + 1));
    }
    for (std::int64_t done = 0; done < total; done += chunk) {
        if (cancelled(cancel))
            return false;
        const int n = int(std::min<std::int64_t>(chunk, total - done));
        src.read_samples(first + done, n, buf.data());
        for (int b = 0; b + kBlock <= n; b += kBlock) {
            double e = 0;
            for (int i = b; i < b + kBlock; ++i) {
                const double m = 0.5 * (buf[2 * i] + buf[2 * i + 1]);
                e += m * m;
            }
            energy.push_back(float(e / kBlock));
        }
        if (fine)
            for (int b = 0; b + kFineDiv <= n; b += kFineDiv) {
                float s = 0;
                for (int i = b; i < b + kFineDiv; ++i)
                    s += buf[2 * i] + buf[2 * i + 1];
                fine->push_back(s / (2 * kFineDiv));
            }
        if (progress && total > 0)
            progress(p0 + (p1 - p0) * double(done + n) / double(total));
    }
    return true;
}

// Onsets: how far the loudness (in dB) rises above the last 10 ms, so a
// quiet recorder and a loud camera mic look the same. Zero mean.
std::vector<float> onsets(const std::vector<float> &energy) {
    std::vector<float> db(energy.size()), o(energy.size(), 0.f);
    for (std::size_t i = 0; i < energy.size(); ++i)
        db[i] = 10.f * std::log10(energy[i] + 1e-10f);
    constexpr int W = 10;
    double run = 0;
    for (std::size_t i = 0; i < db.size(); ++i) {
        if (i >= W) {
            o[i] = std::max(0.f, db[i] - float(run / W));
            run -= db[i - W];
        }
        run += db[i];
    }
    double mean = 0;
    for (float v : o)
        mean += v;
    mean /= std::max<std::size_t>(1, o.size());
    for (float &v : o)
        v -= float(mean);
    return o;
}

using cf = std::complex<float>;

// In-place radix-2 FFT; n is a power of two.
void fft(std::vector<cf> &a, bool inverse) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(a[i], a[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = 2 * M_PI / double(len) * (inverse ? 1 : -1);
        const std::size_t half = len / 2;
        // Twiddles in double, so long transforms stay accurate.
        std::vector<cf> w(half);
        for (std::size_t k = 0; k < half; ++k)
            w[k] = cf(float(std::cos(ang * double(k))), float(std::sin(ang * double(k))));
        for (std::size_t i = 0; i < n; i += len)
            for (std::size_t k = 0; k < half; ++k) {
                const cf u = a[i + k], v = a[i + k + half] * w[k];
                a[i + k] = u + v;
                a[i + k + half] = u - v;
            }
    }
}

}  // namespace

SyncResult find_sync(const std::string &camera, Micros cam_in, Micros cam_out, const std::string &recorder,
                     const std::function<void(double)> &progress, const std::atomic<bool> *cancel) {
    SyncResult r;
    MediaItem cm, rm;
    std::string err;
    if (!probe_media(camera, cm, &err) || !cm.has_audio) {
        r.error = "The clip has no sound to line up with.";
        return r;
    }
    if (!probe_media(recorder, rm, &err) || !rm.has_audio) {
        r.error = "The recording has no sound.";
        return r;
    }
    cam_in = std::max<Micros>(0, cam_in);
    if (cm.duration > 0)
        cam_out = std::min(cam_out, cm.duration);
    cam_out = std::min(cam_out, cam_in + kMaxCamera);
    if (cam_out - cam_in < kSecond) {
        r.error = "The clip is too short to line up (under a second).";
        return r;
    }
    const Micros rec_len = std::min(rm.duration, kMaxRecorder);
    if (rec_len < kSecond) {
        r.error = "The recording is too short.";
        return r;
    }

    std::vector<float> ce, re, cfine;
    if (!decode(camera, cam_in, cam_out - cam_in, ce, &cfine, progress, 0.0, 0.15, cancel) ||
        !decode(recorder, 0, rec_len, re, nullptr, progress, 0.15, 0.85, cancel)) {
        r.error = "Cancelled.";
        return r;
    }
    const std::vector<float> a = onsets(ce), b = onsets(re);

    // c(L) = sum a[i] b[i + L]: recorder index = camera index + L.
    std::size_t n = 1;
    while (n < a.size() + b.size())
        n <<= 1;
    std::vector<cf> fa(n), fb(n);
    for (std::size_t i = 0; i < a.size(); ++i)
        fa[i] = a[i];
    for (std::size_t i = 0; i < b.size(); ++i)
        fb[i] = b[i];
    fft(fa, false);
    if (cancelled(cancel)) {
        r.error = "Cancelled.";
        return r;
    }
    fft(fb, false);
    for (std::size_t i = 0; i < n; ++i)
        fa[i] = std::conj(fa[i]) * fb[i];
    fa.swap(fb);
    std::vector<cf>().swap(fa);
    fft(fb, true);
    if (progress)
        progress(0.92);

    // Lags from -(a-1) to b-1. Only lags where at least half the camera
    // sound (or half the recording) overlaps count, so a few edge samples
    // can't win.
    const long long na = (long long)a.size(), nb = (long long)b.size();
    const long long need = std::min(na, nb) / 2;
    auto corr = [&](long long L) { return fb[std::size_t(L >= 0 ? L : (long long)n + L)].real(); };
    long long best = 0;
    double bv = -1e30;
    for (long long L = -(na - 1); L < nb; ++L) {
        const long long ov = std::min(na, nb - L) - std::max(0LL, -L);
        if (ov < need)
            continue;
        const double v = corr(L);
        if (v > bv) {
            bv = v;
            best = L;
        }
    }
    // The runner-up away from the peak (more than 50 ms off).
    double second = 0;
    for (long long L = -(na - 1); L < nb; ++L) {
        const long long ov = std::min(na, nb - L) - std::max(0LL, -L);
        if (ov < need || std::llabs(L - best) <= 50)
            continue;
        second = std::max(second, double(corr(L)));
    }
    r.confidence = second > 0 ? bv / second : (bv > 0 ? 100.0 : 0.0);
    if (bv <= 0 || r.confidence < kMinSyncConfidence) {
        r.error = "The two recordings don't share a clear sound. Try a longer clip, or one with a clap.";
        return r;
    }

    // Refine to 1/8 ms on the waveforms around the peak (either polarity:
    // one mic may be wired inverted).
    // best is from the camera's in point; the offset is for source time.
    const Micros coarse = Micros(best) * (kSecond / kEnvRate) - cam_in;
    Micros offset = coarse;
    {
        const int fr = AudioSource::kRate / kFineDiv;  // 8000
        const int span = fr / 500;                     // +-2 ms
        const std::size_t use = std::min<std::size_t>(cfine.size(), std::size_t(fr) * 30);
        const Micros rec_from = cam_in + coarse - 4000;  // 4 ms early
        std::vector<float> rfine;
        std::vector<float> dummy;
        if (rec_from + Micros(use) * kSecond / fr + 8000 > 0) {
            const Micros from = std::max<Micros>(0, rec_from);
            if (decode(recorder, from, Micros(use) * kSecond / fr + 8000, dummy, &rfine, {}, 0, 0, cancel)) {
                // rfine[k] is recorder time from + k/fr; camera sample i is at
                // cam_in + i/fr; lag in samples s: recorder = camera + coarse + s/fr.
                const long long base = (long long)std::llround(double(cam_in + coarse - from) * fr / kSecond);
                double bestv = -1;
                int bests = 0;
                for (int s = -span; s <= span; ++s) {
                    double acc = 0;
                    for (std::size_t i = 0; i < use; ++i) {
                        const long long k = base + (long long)i + s;
                        if (k < 0 || k >= (long long)rfine.size())
                            continue;
                        acc += double(cfine[i]) * rfine[std::size_t(k)];
                    }
                    if (std::fabs(acc) > bestv) {
                        bestv = std::fabs(acc);
                        bests = s;
                    }
                }
                offset = coarse + Micros(bests) * kSecond / fr;
            }
        }
    }
    if (progress)
        progress(1.0);
    r.ok = true;
    r.offset = offset;
    return r;
}

int apply_sync(Project &p, int video_id, const MediaItem &recorder, Micros offset, int audio_id, std::string *error) {
    auto fail = [&](const char *msg) {
        if (error)
            *error = msg;
        return 0;
    };
    const Clip *v = p.clip(video_id);
    const Track *vt = p.track_of(video_id);
    if (!v || !vt || !vt->picture() || v->kind != ClipKind::Media)
        return fail("Pick a video clip to sync.");
    if (v->hold > 0 || v->speed != 1.0)
        return fail("Sync works on clips at normal speed.");
    if (!p.editable(video_id))
        return fail("The clip's track is locked.");
    Micros rin = v->in + offset, rout = v->out + offset;
    Micros start = v->start;
    if (rin < 0) {
        start += -rin;
        rin = 0;
    }
    if (recorder.duration > 0)
        rout = std::min(rout, recorder.duration);
    if (rout - rin < p.frame_time(1))
        return fail("The recording doesn't cover any of this clip.");

    Project t = p;
    const int old_partner = v->link;
    int aid = audio_id;
    if (aid) {
        Clip *a = t.clip(aid);
        const Track *at = t.track_of(aid);
        if (!a || !at || at->kind != TrackKind::Audio || aid == video_id)
            return fail("Pick a sound clip to sync to.");
        if (!t.editable(aid))
            return fail("The sound clip's track is locked.");
        t.unlink(aid);
        a = t.clip(aid);
        if (!t.is_free(at->id, start, rout - rin, aid))
            return fail("There is no room for the synced sound on its track.");
        a->in = rin;
        a->out = rout;
        a->start = start;
        a->speed = 1.0;
        a->hold = 0;
        a->transition = 0;
        a->keys.clear();
        if (a->path != recorder.path) {
            a->path = recorder.path;
            a->name = recorder.name;
        }
        a->source_length = recorder.duration;
        t.touch();
    } else {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = recorder.path;
        c.name = recorder.name;
        c.in = rin;
        c.out = rout;
        c.start = start;
        c.source_length = recorder.duration;
        int track = 0;
        for (const Track &tr : t.tracks)
            if (tr.kind == TrackKind::Audio && !tr.locked && tr.id != (t.track_of(old_partner) ? t.track_of(old_partner)->id : -1) &&
                t.is_free(tr.id, start, rout - rin)) {
                track = tr.id;
                break;
            }
        if (!track)
            track = t.add_track_sorted(TrackKind::Audio, "Sound");
        if (!track)
            return fail("There is no free sound track (four is the most).");
        aid = t.add_clip(track, c);
        if (!aid)
            return fail("There is no room for the synced sound.");
        if (!t.media_item(recorder.path))
            t.add_media(recorder);
    }
    if (old_partner && old_partner != aid) {
        t.unlink(video_id);
        if (Clip *cam = t.clip(old_partner))
            cam->volume = 0;
    }
    if (!t.link(video_id, aid))
        return fail("Could not link the sound to the clip.");
    if (!t.validate().empty())
        return fail("The synced sound didn't fit.");
    p = std::move(t);
    p.touch();
    return aid;
}

}  // namespace lve
