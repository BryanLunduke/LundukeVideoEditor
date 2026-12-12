// SPDX-License-Identifier: GPL-3.0-or-later
// Perf round 1, item 3: an export rendered by parallel workers is the same
// file content as the single render loop: every frame identical, none
// dropped or repeated, the sound identical and in sync; cancelling works.
#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/samples.hpp"
#include "check.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

using namespace lve;

namespace {

std::uint64_t hash_frame(const AVFrame *f) {
    std::uint64_t h = 1469598103934665603ull;
    const int planes = 3;
    for (int p = 0; p < planes; ++p) {
        const int w = p ? (f->width + 1) / 2 : f->width, ht = p ? (f->height + 1) / 2 : f->height;
        for (int y = 0; y < ht; ++y)
            for (int x = 0; x < w; ++x) {
                h ^= f->data[p][std::ptrdiff_t(y) * f->linesize[p] + x];
                h *= 1099511628211ull;
            }
    }
    return h;
}

struct Decoded {
    std::vector<Micros> pts;
    std::vector<std::uint64_t> hashes;
    std::vector<float> sound;
};

Decoded decode(const std::string &path, double seconds) {
    Decoded d;
    {
        VideoSource v(path, 1);
        for (const AVFrame *f = v.frame_at(0); f; f = v.next_frame()) {
            d.pts.push_back(v.pts());
            d.hashes.push_back(hash_frame(f));
        }
    }
    AudioSource a(path);
    const int n = int(seconds * AudioSource::kRate);
    d.sound.resize(std::size_t(n) * 2);
    a.read(0, n, d.sound.data());
    return d;
}

}  // namespace

int main() {
    gchar *td = g_dir_make_tmp("lve-pexport-XXXXXX", nullptr);
    const std::string dir = td;
    g_free(td);
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_unsetenv("LVE_EXPORT_RENDER_THREADS");
    const double len = 6.0;
    make_samples(dir, len, false);
    Project p = sample_project(dir, len);
    int n = 0;
    for (auto &t : p.tracks)
        for (auto &c : t.clips) {
            if (c.kind != ClipKind::Media)
                continue;
            static const char *fx[] = {"sepia", "eq", "blur", "vignette"};
            c.effects.push_back(make_effect(fx[n++ % 4]));
        }

    auto run = [&](int threads, const std::string &name) {
        ExportSettings s = preset_settings("youtube-1080p");
        s.path = dir + "/" + name + ".mkv";
        s.width = 640;
        s.height = 360;
        s.video_codec = "ffv1";
        s.audio_codec = "flac";
        s.render_threads = threads;
        const ExportResult r = export_project(p, s);
        CHECK(r.ok);
        return r;
    };
    const ExportResult serial = run(1, "serial");
    const Decoded ref = decode(dir + "/serial.mkv", len);
    const long want = long(std::lround(len * p.fps()));
    std::printf("serial: %ld frames, %zu decoded\n", serial.frames, ref.pts.size());
    CHECK(serial.frames == want && long(ref.pts.size()) == want);

    for (int threads : {2, 3, 4}) {
        const ExportResult par = run(threads, "par" + std::to_string(threads));
        const Decoded got = decode(dir + "/par" + std::to_string(threads) + ".mkv", len);
        CHECK(par.frames == serial.frames);
        CHECK(got.pts.size() == ref.pts.size());
        int wrong = 0, bad_pts = 0;
        for (std::size_t i = 0; i < std::min(got.pts.size(), ref.pts.size()); ++i) {
            wrong += got.hashes[i] != ref.hashes[i];
            bad_pts += got.pts[i] != ref.pts[i];
        }
        // No frame dropped or repeated: strictly one frame interval apart.
        int gaps = 0;
        const Micros frame = Micros(std::lround(1e6 / p.fps()));
        for (std::size_t i = 1; i < got.pts.size(); ++i)
            gaps += std::llabs((got.pts[i] - got.pts[i - 1]) - frame) > 1000;
        double maxd = 0;
        for (std::size_t i = 0; i < ref.sound.size(); ++i)
            maxd = std::max(maxd, double(std::fabs(ref.sound[i] - got.sound[i])));
        std::printf("%d workers: %zu frames, %d differ, %d pts differ, %d gaps, sound max diff %g\n", threads,
                    got.pts.size(), wrong, bad_pts, gaps, maxd);
        CHECK(wrong == 0 && bad_pts == 0 && gaps == 0);
        CHECK(maxd == 0);
    }

    // Cancelling part way through a parallel export leaves nothing.
    {
        ExportSettings s = preset_settings("youtube-1080p");
        s.path = dir + "/cancel.mp4";
        s.width = 640;
        s.height = 360;
        s.speed = "ultrafast";
        s.render_threads = 3;
        s.progress = [](double f) { return f < 0.3; };
        const ExportResult r = export_project(p, s);
        CHECK(r.cancelled && !r.ok);
        CHECK(!g_file_test(s.path.c_str(), G_FILE_TEST_EXISTS));
    }
    std::printf("parallel_export OK\n");
    return 0;
}
