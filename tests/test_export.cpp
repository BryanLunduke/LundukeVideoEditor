// SPDX-License-Identifier: GPL-3.0-or-later
// Headless export through the presets: the files are what was asked for,
// cancel and failure leave nothing behind and never touch an older file,
// ranges and custom sizes work.

#include "../src/engine/effects.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/samples.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <string>

using namespace lve;

namespace {

std::string dir;

bool has_partial() {
    GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
    bool found = false;
    while (const char *n = g_dir_read_name(d))
        found |= std::string(n).find(".partial") != std::string::npos;
    g_dir_close(d);
    return found;
}

MediaItem probe(const std::string &path) {
    MediaItem m;
    std::string error;
    if (!probe_media(path, m, &error))
        std::fprintf(stderr, "probe %s: %s\n", path.c_str(), error.c_str());
    return m;
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

}  // namespace

int main() {
    gchar *d = g_dir_make_tmp("lve-export-XXXXXX", nullptr);
    dir = d;
    g_free(d);
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    make_samples(dir, 3, false);
    Project p = sample_project(dir, 4.0);
    // Effects and a crossfade go through export too.
    for (auto &t : p.tracks)
        for (auto &c : t.clips) {
            if (t.kind == TrackKind::Video && c.fit)
                c.effects.push_back(make_effect("sepia"));
            if (t.kind == TrackKind::Audio)
                c.effects.push_back(make_effect("eq"));
        }
    CHECK(p.validate().empty());
    const double len = double(p.duration()) / kSecond;
    CHECK(near(len, 4.0, 0.05));

    // 720p MP4.
    {
        ExportSettings s = preset_settings("small-720p");
        s.path = dir + "/small.mp4";
        s.speed = "ultrafast";
        double last = -1;
        bool monotonic = true;
        s.progress = [&](double f) {
            monotonic &= f >= last;
            last = f;
            return true;
        };
        const ExportResult r = export_project(p, s);
        CHECK(r.ok);
        CHECK(monotonic && last > 0.95);
        const MediaItem m = probe(s.path);
        CHECK(m.width == 1280 && m.height == 720);
        CHECK(m.has_audio && m.has_video);
        CHECK(m.codecs == "H.264 + AAC");
        CHECK(near(double(m.duration) / kSecond, len, 0.15));
        CHECK(!has_partial());
        std::printf("small-720p: %.2fx real time\n", r.realtime_factor);
    }

    // Open formats: AV1 (or VP9 fallback) + Opus in WebM, at a small size.
    {
        ExportSettings s = preset_settings("open-av1");
        s.path = dir + "/open.webm";
        s.width = 640;
        s.height = 360;
        s.speed = "veryfast";
        const ExportResult r = export_project(p, s);
        CHECK(r.ok);
        if (!r.ok)
            std::fprintf(stderr, "open-av1: %s\n", r.error.c_str());
        const MediaItem m = probe(s.path);
        CHECK(m.width == 640 && m.height == 360 && m.has_audio);
        CHECK(m.codecs.find("AV1") != std::string::npos && m.codecs.find("Opus") != std::string::npos);
    }
    if (Writer::encoder_available("libvpx-vp9")) {
        ExportSettings s = preset_settings("open-av1");
        s.video_codec = "libvpx-vp9";
        s.path = dir + "/vp9.webm";
        s.width = 640;
        s.height = 360;
        s.speed = "veryfast";
        const ExportResult r = export_project(p, s);
        CHECK(r.ok);
        CHECK(probe(s.path).codecs.find("VP9") != std::string::npos);
    }

    // Archive: MKV with FLAC, at the project's frame rate, custom 25 fps too.
    {
        ExportSettings s = preset_settings("archive");
        s.path = dir + "/archive.mkv";
        s.width = 960;
        s.height = 540;
        s.speed = "ultrafast";
        s.fps_num = 25;
        const ExportResult r = export_project(p, s);
        CHECK(r.ok);
        const MediaItem m = probe(s.path);
        CHECK(m.codecs == "H.264 + FLAC");
        CHECK(near(m.fps, 25, 0.01));
        CHECK(r.frames == long(std::lround(len * 25)));
    }

    // Audio only, in each audio format, with loudness normalisation.
    for (const char *ext : {"opus", "flac", "mp3", "wav"}) {
        ExportSettings s = preset_settings("audio-only");
        s.path = dir + "/audio." + ext;
        s.audio_codec = std::string(ext) == "opus" ? "libopus" : std::string(ext) == "flac" ? "flac"
                        : std::string(ext) == "mp3" ? "libmp3lame" : "pcm_s16le";
        s.loudnorm = std::string(ext) == "opus";
        if (!Writer::encoder_available(s.audio_codec))
            continue;
        const ExportResult r = export_project(p, s);
        CHECK(r.ok);
        if (!r.ok)
            std::fprintf(stderr, "audio %s: %s\n", ext, r.error.c_str());
        const MediaItem m = probe(s.path);
        CHECK(m.has_audio && !m.has_video);
        CHECK(near(double(m.duration) / kSecond, len, 0.2));
    }

    // A range: 1 s to 2.5 s.
    {
        ExportSettings s = preset_settings("small-720p");
        s.path = dir + "/range.mp4";
        s.speed = "ultrafast";
        s.start = kSecond;
        s.end = 2 * kSecond + kSecond / 2;
        const ExportResult r = export_project(p, s);
        CHECK(r.ok && r.frames == 45);
        CHECK(near(double(probe(s.path).duration) / kSecond, 1.5, 0.1));
    }

    // Cancel half way: nothing written, an older file of that name kept.
    {
        const std::string target = dir + "/small.mp4";
        GStatBuf before;
        g_stat(target.c_str(), &before);
        ExportSettings s = preset_settings("youtube-1080p");
        s.path = target;
        s.speed = "ultrafast";
        s.progress = [](double f) { return f < 0.3; };
        const ExportResult r = export_project(p, s);
        CHECK(!r.ok && r.cancelled);
        GStatBuf after;
        CHECK(g_stat(target.c_str(), &after) == 0 && after.st_size == before.st_size &&
              after.st_mtime == before.st_mtime);
        CHECK(!has_partial());
    }

    // Failures are reported, not thrown, and leave nothing.
    {
        ExportSettings s = preset_settings("small-720p");
        s.path = dir + "/no-such-dir/out.mp4";
        const ExportResult r = export_project(p, s);
        CHECK(!r.ok && !r.cancelled && !r.error.empty());
        ExportSettings e = preset_settings("small-720p");
        e.path = dir + "/empty.mp4";
        const ExportResult r2 = export_project(Project(), e);
        CHECK(!r2.ok && !r2.error.empty());
        CHECK(!g_file_test(e.path.c_str(), G_FILE_TEST_EXISTS));
        CHECK(!has_partial());
    }

    // Offline media exports as black and silence instead of failing.
    {
        Project q = p;
        for (auto &t : q.tracks)
            for (auto &c : t.clips)
                if (c.kind == ClipKind::Media && t.kind == TrackKind::Video && c.fit) {
                    c.path = dir + "/gone.mp4";
                    break;
                }
        ExportSettings s = preset_settings("small-720p");
        s.path = dir + "/offline.mp4";
        s.speed = "ultrafast";
        const ExportResult r = export_project(q, s);
        CHECK(r.ok);
    }

    // The estimate is in the right ballpark of the 720p result.
    {
        ExportSettings s = preset_settings("small-720p");
        const double est = estimate_bytes(p, s);
        CHECK(est > 10e3 && est < 50e6);
    }

    // Clean up.
    gchar *cmd = g_strdup_printf("rm -rf '%s'", dir.c_str());
    if (std::system(cmd) != 0)
        std::fprintf(stderr, "cleanup failed\n");
    g_free(cmd);
    return failures == 0 ? 0 : 1;
}
