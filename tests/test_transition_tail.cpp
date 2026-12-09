// SPDX-License-Identifier: GPL-3.0-or-later
// A transition from a clip trimmed to the end of its file: the picture
// must not freeze and the sound must not drop out.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdio>

using namespace lve;

namespace {

constexpr Micros S = kSecond;

Clip media(const std::string &path, Micros in, Micros out, Micros start, Micros len) {
    Clip c;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = len;
    return c;
}

double rms(const Project &p, Micros from, double seconds) {
    AudioMixer m(p, AV_SAMPLE_FMT_FLT, 1024);
    m.seek(from);
    double sum = 0;
    long n = 0;
    while (n < long(seconds * 48000)) {
        FramePtr f = m.next();
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        for (int i = 0; i < f->nb_samples && n < long(seconds * 48000); ++i, ++n)
            sum += double(d[2 * i]) * d[2 * i];
    }
    return std::sqrt(sum / std::max(1L, n));
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-tail-XXXXXX");
    const std::string count = dir + "/count.mp4", flat = dir + "/flat.mp4";
    testmedia::make_video(count, 64, 36, 60, 30, [](int n, int, int) { return 16 + 3 * n; });
    testmedia::make_video(flat, 64, 36, 60, 30, [](int, int, int) { return 200; });
    const std::string tone = dir + "/tone.wav";
    testmedia::make_audio(tone, 2.0, [](std::int64_t i) { return float(0.5 * std::sin(2 * M_PI * 440 * i / 48000.0)); });
    const double full = 0.5 / std::sqrt(2.0);

    // Outgoing: the last second of its file. Incoming: has a second before its in point.
    {
        Project p;
        p.width = 64;
        p.height = 36;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        const int out = p.add_clip(v, media(count, S, 2 * S, 0, 2 * S));
        const int in = p.add_clip(v, media(flat, S, 2 * S, S, 2 * S));
        const int aout = p.add_clip(a, media(tone, S, 2 * S, 0, 2 * S));
        const int ain = p.add_clip(a, media(tone, S, 2 * S, S, 2 * S));
        CHECK(p.set_transition(in, S / 2) == S / 2);
        CHECK(p.set_transition(ain, S / 2) == S / 2);
        CHECK(p.transition_lead(*p.clip(in)) == S / 2);
        CHECK(p.transition_lead(*p.clip(ain)) == S / 2);
        (void)out;
        (void)aout;
        // Half way through the transition (before the cut): both, moving.
        CHECK(p.layers_at(3 * S / 4).size() == 2);
        CHECK(p.layers_at(S + S / 4).size() == 1);  // after the cut: just the incoming
        CHECK(std::fabs(p.transition_progress(*p.clip(in), 3 * S / 4) - 0.5) < 0.01);
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        Compositor comp(p, o);
        const double mid = testmedia::luma(comp.render(3 * S / 4).get(), 20, 10, 20, 10);
        const double mid2 = testmedia::luma(comp.render(3 * S / 4 + S / 10).get(), 20, 10, 20, 10);
        const double after = testmedia::luma(comp.render(S + S / 4).get(), 20, 10, 20, 10);
        // Outgoing at 1.75 s of its file (frame 52: 172) half over the incoming (200).
        std::printf("tail: mid %.1f, 0.1 s later %.1f, after %.1f\n", mid, mid2, after);
        CHECK(std::fabs(mid - 186) < 6);
        CHECK(mid2 != mid);  // still moving
        CHECK(std::fabs(after - 200) < 4);
        // Sound: no hole around the cut.
        const double r1 = rms(p, 3 * S / 4 - S / 20, 0.1), r2 = rms(p, S, 0.1), r3 = rms(p, S + S / 2, 0.1);
        std::printf("tail sound: %.3f %.3f %.3f (one tone %.3f)\n", r1, r2, r3, full);
        CHECK(r1 > 0.3 * full);
        CHECK(std::fabs(r2 - full) < 0.03);
        CHECK(std::fabs(r3 - full) < 0.03);
    }

    // Neither has spare media: the old way (outgoing holds), but the sound
    // fades out where the media ends instead of stopping dead.
    {
        Project p;
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        p.add_clip(a, media(tone, S, 2 * S, 0, 2 * S));
        const int ain = p.add_clip(a, media(tone, 0, S, S, 2 * S));
        CHECK(p.set_transition(ain, S / 2) == S / 2);
        CHECK(p.transition_lead(*p.clip(ain)) == 0);
        const double r = rms(p, S + S / 4, 0.05);
        std::printf("no spare media: %.3f at the transition's middle\n", r);
        CHECK(r > 0.2 * full);
    }
    // Plenty of media: unchanged (no lead).
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        p.add_clip(v, media(count, 0, S, 0, 2 * S));
        const int in = p.add_clip(v, media(flat, S, 2 * S, S, 2 * S));
        CHECK(p.set_transition(in, S / 2) == S / 2);
        CHECK(p.transition_lead(*p.clip(in)) == 0);
        CHECK(p.layers_at(S + S / 4).size() == 2);
    }

    for (const auto &f : {count, flat, tone})
        g_remove(f.c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
