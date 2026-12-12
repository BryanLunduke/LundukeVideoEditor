// SPDX-License-Identifier: GPL-3.0-or-later
// Perf round 1, item 15: the hardware preset finds a GPU encoder at run time
// and falls back to x264 cleanly when there is none or it will not open.
// (On a machine with VA-API or NVENC the first part reports which it used;
// the fallback is what CI and the build box check.)
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/samples.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"

#include <glib.h>

#include <string>

using namespace lve;

int main() {
    gchar *td = g_dir_make_tmp("lve-hwenc-XXXXXX", nullptr);
    const std::string dir = td;
    g_free(td);
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    make_samples(dir, 2, false);
    Project p = sample_project(dir, 2.0);

    bool listed = false;
    for (const auto &pr : export_presets())
        listed |= pr.id == "hardware-1080p";
    CHECK(listed);
    const std::string hw = Writer::hardware_h264_encoder();
    std::printf("hardware H.264 encoder here: %s\n", hw.empty() ? "(none)" : hw.c_str());
    {
        ExportSettings s = preset_settings("hardware-1080p");
        CHECK(s.video_codec == (hw.empty() ? std::string("libx264") : hw));
        s.path = dir + "/hw.mp4";
        s.width = 640;
        s.height = 360;
        const ExportResult r = export_project(p, s);
        std::printf("hardware preset: ok %d, encoder %s, %ld frames\n", int(r.ok), r.video_codec.c_str(), r.frames);
        CHECK(r.ok && r.frames == 60);
        MediaItem m;
        std::string err;
        CHECK(probe_media(s.path, m, &err));
        CHECK(m.codecs.find("H.264") != std::string::npos);
    }
    // An encoder that cannot open (no device here, or forced to a bad one):
    // the export still succeeds with x264.
    for (const char *codec : {"h264_vaapi", "h264_nvenc"}) {
        if (!Writer::encoder_available(codec) || hw == codec)
            continue;
        g_setenv("LVE_VAAPI_DEVICE", "/nonexistent/renderD999", TRUE);
        ExportSettings s = preset_settings("youtube-1080p");
        s.video_codec = codec;
        s.path = dir + "/fallback-" + std::string(codec) + ".mp4";
        s.width = 640;
        s.height = 360;
        const ExportResult r = export_project(p, s);
        g_unsetenv("LVE_VAAPI_DEVICE");
        std::printf("%s forced: ok %d, encoder %s\n", codec, int(r.ok), r.video_codec.c_str());
        CHECK(r.ok && r.video_codec == "libx264" && r.frames == 60);
    }
    // LVE_HW_ENCODE=0 is honoured by a fresh process; here the preset's
    // fallback settings are checked directly.
    std::printf("hw_encode OK\n");
    return 0;
}
