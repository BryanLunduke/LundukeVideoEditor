// SPDX-License-Identifier: GPL-3.0-or-later
// FW10: sound on retimed clips stays locked to the picture. Short bursts
// every 0.5 s of source go through the mixer at several speeds, from the
// start and after a seek, for a minute; each must land where the picture
// shows it (source time / speed), without drift.

#include "../src/engine/audio_mixer.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>

using namespace lve;

namespace {

std::string dir;
constexpr int kRate = 48000, kEvery = kRate / 2, kBurst = 48;

std::string write_bursts(double seconds) {
    const std::string path = dir + "/bursts.wav";
    WriterOptions o;
    o.video = false;
    o.audio = true;
    o.audio_codec = "pcm_s16le";
    Writer w(path, o);
    const std::int64_t total = std::int64_t(seconds * kRate);
    for (std::int64_t pts = 0; pts < total;) {
        FramePtr f = make_frame();
        f->nb_samples = 1024;
        f->format = w.audio_format();
        f->sample_rate = kRate;
        AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&f->ch_layout, &st);
        av_frame_get_buffer(f.get(), 0);
        for (int i = 0; i < 1024; ++i) {
            const std::int64_t n = pts + i;
            const double v = n % kEvery < kBurst ? 0.8 * std::sin(2 * M_PI * 1000.0 * double(n % kEvery) / kRate) : 0;
            for (int ch = 0; ch < 2; ++ch)
                reinterpret_cast<std::int16_t *>(f->data[0])[2 * i + ch] = std::int16_t(v * 32000);
        }
        f->pts = pts;
        pts += 1024;
        w.audio(f.get());
    }
    w.finish();
    return path;
}

// Mean and worst error (ms), and first/last error, of burst centres.
// `first` / `last` are the fitted error (least squares over all bursts) at
// the start and end of the stretch, so `last - first` is the drift.
void measure(const std::string &path, double speed, Micros seek, double secs, double &mean, double &worst,
             double &first, double &last, int &count) {
    double sx = 0, sy = 0, sxx = 0, sxy = 0, x0 = 0, x1 = 0;
    Project p;
    const int t = p.add_track(TrackKind::Audio, "A");
    Clip c;
    c.path = path;
    c.in = 0;
    c.out = Micros(130) * kSecond;
    c.source_length = c.out;
    p.add_clip(t, c);
    CHECK(p.set_speed(p.tracks[0].clips[0].id, speed));
    AudioMixer m(p, AV_SAMPLE_FMT_FLT, 1024);
    m.seek(seek);
    std::vector<float> all;
    while (all.size() < std::size_t(secs * kRate) * 2) {
        FramePtr f = m.next();
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        all.insert(all.end(), d, d + 2 * f->nb_samples);
    }
    const std::int64_t base = av_rescale(seek, kRate, kSecond);
    const std::int64_t len = std::int64_t(all.size() / 2);
    mean = worst = 0;
    count = 0;
    for (int k = 0; k < 400; ++k) {
        const double expect = (double(k) * kEvery + kBurst / 2.0) / speed - double(base);
        if (expect < 4800 || expect > double(len - 4800))
            continue;
        double e = 0, w = 0;
        for (std::int64_t i = std::int64_t(expect) - 4800; i < std::int64_t(expect) + 4800; ++i) {
            const double v = double(all[std::size_t(2 * i)]) * all[std::size_t(2 * i)];
            e += v * double(i);
            w += v;
        }
        if (w < 1e-6)
            continue;
        const double err = (e / w - expect) * 1000.0 / kRate;
        const double x = expect / kRate;
        if (count == 0)
            x0 = x;
        x1 = x;
        sx += x;
        sy += err;
        sxx += x * x;
        sxy += x * err;
        mean += err;
        worst = std::max(worst, std::fabs(err));
        ++count;
    }
    if (count) {
        mean /= count;
        const double den = count * sxx - sx * sx;
        const double slope = den != 0 ? (count * sxy - sx * sy) / den : 0, icpt = (sy - slope * sx) / count;
        first = icpt + slope * x0;
        last = icpt + slope * x1;
    }
}

}  // namespace

int main() {
    dir = tu::make_tmp("lve-speed-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const std::string path = write_bursts(130);
    for (double speed : {0.5, 0.75, 1.25, 1.5, 2.0}) {
        for (Micros seek : {Micros(0), Micros(3) * kSecond}) {
            double mean, worst, first = 0, last = 0;
            int count;
            measure(path, speed, seek, 60, mean, worst, first, last, count);
            std::fprintf(stderr, "speed %.2f from %.0f s: %d bursts, mean %+.2f ms, worst %.2f ms, fitted drift %+.2f ms\n",
                         speed, double(seek) / kSecond, count, mean, worst, last - first);
            CHECK(count > 40);
            // Before FW10 (atempo): -10 .. -27 ms mean, a 15 ms saw-tooth.
            CHECK(std::fabs(mean) < 1.5);
            CHECK(worst < 3.0);
            CHECK(std::fabs(last - first) < 2.5);  // no drift over a minute (was 15 ms saw-tooth)
        }
    }
    // The lag table is per speed and stable.
    CHECK(AudioMixer::tempo_lag(2.0) == AudioMixer::tempo_lag(2.0));

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
