// SPDX-License-Identifier: GPL-3.0-or-later
// Clip speed (slow and fast motion, pitch kept) and freeze frames: the
// model (lengths, ripple, split, trims), the picture, and the sound.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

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

// Mix `seconds` of the project from `from`, mono (left) floats.
std::vector<float> mix(const Project &p, Micros from, double seconds) {
    AudioMixer m(p, AV_SAMPLE_FMT_FLT, 1024);
    m.seek(from);
    std::vector<float> out;
    while (out.size() < std::size_t(seconds * 48000)) {
        FramePtr f = m.next();
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        for (int i = 0; i < f->nb_samples; ++i)
            out.push_back(d[2 * i]);
    }
    return out;
}

// Middle (s) of the first burst: the energy centre of the sound within
// 0.4 s of where it starts.
double onset(const std::vector<float> &v) {
    std::size_t i = 0;
    while (i < v.size() && std::fabs(v[i]) < 0.2)
        ++i;
    if (i == v.size())
        return -1;
    const std::size_t a = i > 9600 ? i - 9600 : 0, b = std::min(v.size(), i + 19200);
    double sum = 0, w = 0;
    for (std::size_t k = a; k < b; ++k) {
        const double e = double(v[k]) * v[k];
        sum += e * k;
        w += e;
    }
    return sum / w / 48000;
}

// Frequency from zero crossings over [a, b) seconds.
double freq(const std::vector<float> &v, double a, double b) {
    int z = 0;
    for (std::size_t i = std::size_t(a * 48000) + 1; i < std::size_t(b * 48000) && i < v.size(); ++i)
        if ((v[i - 1] < 0) != (v[i] < 0))
            ++z;
    return z / 2.0 / (b - a);
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-speed-XXXXXX");

    // ---- Model.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        const int c1 = p.add_clip(v, media("x.mp4", 0, 4 * S, 0, 10 * S));
        const int c1a = p.add_clip(a, media("x.mp4", 0, 4 * S, 0, 10 * S));
        const int c2 = p.add_clip(v, media("x.mp4", 0, 2 * S, 4 * S, 10 * S));
        CHECK(p.link(c1, c1a));
        // Twice as fast: half as long; the next clip closes up.
        CHECK(p.set_speed(c1, 2.0));
        CHECK(p.clip(c1)->duration() == 2 * S && p.clip(c1a)->duration() == 2 * S);
        CHECK(p.clip(c1a)->speed == 2.0);
        CHECK(p.clip(c2)->start == 2 * S);
        CHECK(p.clip(c1)->source_time(1 * S) == 2 * S);
        // Half speed: twice as long; the next clip moves out of the way.
        CHECK(p.set_speed(c1, 0.5));
        CHECK(p.clip(c1)->duration() == 8 * S && p.clip(c2)->start == 8 * S);
        CHECK(p.validate().empty());
        // Limits.
        CHECK(p.set_speed(c1, 10.0) && p.clip(c1)->speed == Project::kMaxSpeed);
        CHECK(p.set_speed(c1, 0.01) && p.clip(c1)->speed == Project::kMinSpeed);
        CHECK(p.set_speed(c1, 1.5));
        // Split at an odd speed: the halves touch, the source carries on.
        const Micros cut = 1234567;
        const int right = p.split(c1, cut);
        CHECK(right);
        const Clip *L = p.clip(c1), *R = p.clip(right);
        CHECK(L->end() == R->start);
        CHECK(std::llabs(L->out - R->in) <= 1);
        CHECK(R->speed == 1.5);
        CHECK(p.validate().empty());
        // Trim the start at speed: the end stays put on the timeline.
        const Micros end = R->end();
        CHECK(p.trim_in(right, R->in + 3 * S / 10));
        CHECK(std::llabs(p.clip(right)->end() - end) <= 1);
        CHECK(std::llabs(p.clip(right)->duration() - Micros(std::llround((R->out - R->in) / 1.5))) <= 1);
        // Text clips have no speed.
        const int tt = p.add_track(TrackKind::Overlay, "Titles");
        Clip t;
        t.kind = ClipKind::Text;
        t.in = 0;
        t.out = S;
        const int tid = p.add_clip(tt, t);
        CHECK(!p.set_speed(tid, 2.0));
    }

    // ---- Picture: frame n has luma 16 + 3n (60 frames at 30 fps).
    const std::string vid = dir + "/count.mp4";
    testmedia::make_video(vid, 64, 36, 60, 30, [](int n, int, int) { return 16 + 3 * n; });
    {
        Project p;
        p.width = 64;
        p.height = 36;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        const int c = p.add_clip(v, media(vid, 0, 2 * S, 0, 2 * S));
        CHECK(p.set_speed(c, 2.0));
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        Compositor comp(p, o);
        const double y = testmedia::luma(comp.render(S / 2).get(), 20, 10, 20, 10);  // source 1.0 s = frame 30
        std::printf("speed 2 at 0.5 s: luma %.1f (frame 30 = %d)\n", y, 16 + 90);
        CHECK(std::fabs(y - 106) < 6);

        // Freeze 1 s at 0.25 s (source frame 15): held, then the clip goes on.
        const int f = p.freeze_frame(c, S / 4, S);
        CHECK(f);
        CHECK(p.clip(f)->hold == S && p.clip(f)->duration() == S);
        CHECK(p.validate().empty());
        Compositor comp2(p, o);
        const double a = testmedia::luma(comp2.render(S / 4 + S / 10).get(), 20, 10, 20, 10);
        const double b = testmedia::luma(comp2.render(S / 4 + 9 * S / 10).get(), 20, 10, 20, 10);
        const double after = testmedia::luma(comp2.render(S / 4 + S + S / 4).get(), 20, 10, 20, 10);
        std::printf("freeze: %.1f %.1f, after %.1f\n", a, b, after);
        CHECK(std::fabs(a - b) < 2);
        CHECK(std::fabs(a - (16 + 3 * 15)) < 6);
        CHECK(std::fabs(after - (16 + 3 * 30)) < 6);  // 0.25 s later at 2x = 0.5 s of source more
        // A freeze frame's edges change its length, not its frame.
        CHECK(!p.trim_out(f, p.clip(f)->out + S / 2));  // the rest of the clip is in the way
        CHECK(p.trim_out(f, p.clip(f)->out - S / 2));
        CHECK(p.clip(f)->hold == S / 2 && p.clip(f)->in + 1 == p.clip(f)->out);
        const Micros next = p.clip(f)->end() + S / 2;
        CHECK(p.trim_out(f, p.clip(f)->out + S / 2, true, true));  // ripple pushes it along
        CHECK(p.clip(f)->hold == S && p.validate().empty());
        CHECK(p.duration() > next);
    }

    // ---- Sound: a 440 Hz tone with a burst marker (silence elsewhere).
    const std::string wav = dir + "/tone.wav";
    testmedia::make_audio(wav, 4.0, [](std::int64_t i) {
        const double t = double(i) / 48000;
        const bool on = (t >= 1.0 && t < 1.1) || (t >= 2.0 && t < 3.0);
        return on ? float(0.6 * std::sin(2 * M_PI * 440 * t)) : 0.f;
    });
    for (double speed : {2.0, 0.5, 1.5}) {
        Project p;
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        const int c = p.add_clip(a, media(wav, 0, 4 * S, 0, 4 * S));
        CHECK(p.set_speed(c, speed));
        const double len = 4.0 / speed;
        const auto v = mix(p, 0, std::min(len, 7.0));
        const double burst = onset(v);
        const double tone_at = 2.0 / speed;
        const double f = freq(v, tone_at + 0.1, tone_at + 0.1 + 0.4 / speed);
        const double mid = 1.05 / speed;  // the burst is 0.1 s long
        std::printf("speed %.2f: burst centre %.3f s (want %.3f), tone %.0f Hz\n", speed, burst, mid, f);
        CHECK(std::fabs(burst - mid) < 0.02);
        CHECK(std::fabs(f - 440) < 25);  // pitch kept
        // From a seek part way in: same timing.
        const Micros from = Micros((mid - 0.5) * S);
        const auto w = mix(p, from, 1.0);
        const double b2 = onset(w);
        std::printf("  after seek: burst centre %.3f s (want 0.500)\n", b2);
        CHECK(std::fabs(b2 - 0.5) < 0.02);
    }

    // ---- File: speed and freeze frames survive a save; they make it a v2 file.
    {
        Project p;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        const int c = p.add_clip(v, media(vid, 0, 2 * S, 0, 2 * S));
        std::string x1 = project_to_xml(p, dir);
        CHECK(x1.find("version=\"1\"") != std::string::npos);  // nothing new: older versions still open it
        CHECK(p.set_speed(c, 0.5));
        const int f = p.freeze_frame(c, S, S / 2);
        CHECK(f);
        const std::string x = project_to_xml(p, dir);
        CHECK(x.find("version=\"2\"") != std::string::npos);
        Project q;
        std::string err;
        CHECK(project_from_xml(x, dir, q, &err));
        CHECK(q.clip(c) && q.clip(c)->speed == 0.5);
        CHECK(q.clip(f) && q.clip(f)->hold == S / 2);
        CHECK(q.duration() == p.duration());
    }

    // ---- A real export: 2x video with its sound at 2x, then a freeze.
    {
        Project p;
        p.width = 64;
        p.height = 36;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        const int c = p.add_clip(v, media(vid, 0, 2 * S, 0, 2 * S));
        const int ca = p.add_clip(a, media(wav, 0, 2 * S, 0, 4 * S));
        CHECK(p.link(c, ca));
        CHECK(p.set_speed(c, 2.0));
        CHECK(p.clip(ca)->duration() == S);
        CHECK(p.freeze_frame(c, S / 2, S / 2));
        CHECK(p.duration() == S + S / 2);
        ExportSettings es;
        es.path = dir + "/out.mp4";
        es.speed = "ultrafast";
        const ExportResult r = export_project(p, es);
        std::printf("export: ok %d, %.2f s of video, %ld frames\n", r.ok, r.seconds_of_video, r.frames);
        CHECK(r.ok);
        MediaItem m;
        CHECK(probe_media(es.path, m, nullptr));
        std::printf("exported file: %.3f s, %dx%d, audio %d\n", double(m.duration) / S, m.width, m.height, m.has_audio);
        CHECK(std::llabs(m.duration - (S + S / 2)) < S / 10);
        CHECK(m.has_audio);
        g_remove(es.path.c_str());
    }

    g_remove(vid.c_str());
    g_remove(wav.c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
