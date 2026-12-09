// SPDX-License-Identifier: GPL-3.0-or-later
// Voice-over recording, fed from FFmpeg's lavfi sine source instead of a
// microphone: the file is 48 kHz stereo WAV, the right length, the right
// pitch (resampled from 44.1 kHz), and it lines up when put on the timeline.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/media.hpp"
#include "../src/preview/recorder.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>

#include <cmath>
#include <cstdio>

using namespace lve;

int main() {
    const std::string dir = testmedia::temp_dir("lve-rec-XXXXXX");
    // A source that ends by itself.
    {
        Recorder r;
        Recorder::Options o;
        o.format = "lavfi";
        o.device = "sine=frequency=440:sample_rate=44100:duration=1.5";
        o.path = dir + "/take1.wav";
        std::string err;
        CHECK(r.start(o, &err));
        for (int i = 0; i < 200 && r.running(); ++i)
            g_usleep(10000);
        const float lvl = r.take_level();
        CHECK(r.stop(&err));
        std::printf("take 1: %.3f s, level %.2f %s\n", r.seconds(), lvl, err.c_str());
        MediaItem m;
        CHECK(probe_media(o.path, m, &err));
        std::printf("file: %.3f s, audio %d, %s\n", double(m.duration) / kSecond, m.has_audio, m.codecs.c_str());
        CHECK(std::llabs(m.duration - 3 * kSecond / 2) < kSecond / 50);
        // On the timeline: a 440 Hz tone, 1/8 of full scale (lavfi's level).
        Project p;
        const int a = p.add_track(TrackKind::Audio, "Audio 1");
        Clip c;
        c.path = o.path;
        c.in = 0;
        c.out = m.duration;
        c.start = 0;
        c.source_length = m.duration;
        CHECK(p.add_clip(a, c));
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        mix.seek(kSecond / 2);
        std::vector<float> v;
        while (v.size() < 24000) {
            FramePtr f = mix.next();
            const float *d = reinterpret_cast<const float *>(f->data[0]);
            for (int i = 0; i < f->nb_samples; ++i)
                v.push_back(d[2 * i]);
        }
        int z = 0;
        double peak = 0;
        for (std::size_t i = 1; i < v.size(); ++i) {
            if ((v[i - 1] < 0) != (v[i] < 0))
                ++z;
            peak = std::max(peak, double(std::fabs(v[i])));
        }
        const double hz = z / 2.0 / (v.size() / 48000.0);
        std::printf("played back: %.0f Hz, peak %.3f\n", hz, peak);
        CHECK(std::fabs(hz - 440) < 10);
        CHECK(peak > 0.05);
        g_remove(o.path.c_str());
    }
    // Stopped by hand part way.
    {
        Recorder r;
        Recorder::Options o;
        o.format = "lavfi";
        o.device = "sine=frequency=1000:sample_rate=48000,arealtime";  // as fast as a microphone
        o.path = dir + "/take2.wav";
        std::string err;
        CHECK(r.start(o, &err));
        g_usleep(300000);
        CHECK(r.running());
        CHECK(r.stop(&err));
        std::printf("take 2: %.3f s\n", r.seconds());
        MediaItem m;
        CHECK(probe_media(o.path, m, &err));
        CHECK(m.duration > kSecond / 10 && m.duration < kSecond);
        CHECK(std::fabs(r.seconds() - double(m.duration) / kSecond) < 0.05);
        g_remove(o.path.c_str());
    }
    // A device that isn't there: a message, no file.
    {
        Recorder r;
        Recorder::Options o;
        o.format = "no-such-input";
        o.path = dir + "/take3.wav";
        std::string err;
        CHECK(!r.start(o, &err));
        std::printf("bad device: %s\n", err.c_str());
        CHECK(!err.empty());
        CHECK(!g_file_test(o.path.c_str(), G_FILE_TEST_EXISTS));
    }
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
