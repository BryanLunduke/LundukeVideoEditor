// SPDX-License-Identifier: GPL-3.0-or-later

#include "application.hpp"
#include "engine/exporter.hpp"
#include "engine/project_io.hpp"
#include "launch.hpp"

#include <glib.h>
extern "C" {
#include <libavutil/log.h>
}

#include <clocale>
#include <cstdio>

#ifndef LVE_VERSION
#define LVE_VERSION "0.1.0"
#endif

namespace {

std::string absolute(const std::string &path) {
    gchar *c = g_canonicalize_filename(path.c_str(), nullptr);
    std::string s = c;
    g_free(c);
    return s;
}

// Headless export: no display needed.
int run_export(const LaunchRequest &r) {
    bool known = false;
    for (const auto &p : lve::export_presets())
        known |= p.id == r.preset;
    if (!known) {
        std::fprintf(stderr, "lunduke-video-editor: unknown preset %s (see --list-presets)\n", r.preset.c_str());
        return 1;
    }
    lve::Project project;
    std::string error;
    std::vector<std::string> missing;
    if (!lve::load_project(absolute(r.items.front()), project, &error, &missing)) {
        std::fprintf(stderr, "lunduke-video-editor: %s\n", error.c_str());
        return 1;
    }
    for (const auto &m : missing)
        std::fprintf(stderr, "lunduke-video-editor: missing media (exported as black/silence): %s\n", m.c_str());
    lve::ExportSettings s = lve::preset_settings(r.preset);
    s.path = absolute(r.export_out);
    int last = -1;
    s.progress = [&last](double f) {
        const int pct = int(f * 100);
        if (pct != last && pct % 10 == 0) {
            std::fprintf(stderr, "\rexport: %3d%%", pct);
            last = pct;
        }
        return true;
    };
    const lve::ExportResult res = lve::export_project(project, s);
    std::fputc('\n', stderr);
    if (!res.ok) {
        std::fprintf(stderr, "lunduke-video-editor: export failed: %s\n", res.error.c_str());
        return 1;
    }
    std::printf("exported %s: %ld frames, %.1f s in %.1f s (%.2fx real time)\n", s.path.c_str(), res.frames,
                res.seconds_of_video, res.wall_seconds, res.realtime_factor);
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    // Media libraries parse and print numbers with the C locale.
    std::setlocale(LC_NUMERIC, "C");
    // Encoders and decoders are chatty; keep warnings and errors only
    // (LVE_DEBUG=1 shows everything).
    if (!g_getenv("LVE_DEBUG"))
        av_log_set_level(AV_LOG_WARNING);

    // Help, version and export must not create a window or need a display.
    const LaunchRequest request = parse_launch_args(argc, argv);
    if (request.help) {
        std::fputs(launch_help_text(), stdout);
        return 0;
    }
    if (request.version) {
        std::printf("lunduke-video-editor %s\n", LVE_VERSION);
        return 0;
    }
    if (!request.unknown.empty()) {
        std::fprintf(stderr, "lunduke-video-editor: unknown option %s\n\n%s", request.unknown.front().c_str(),
                     launch_help_text());
        return 1;
    }
    if (!request.error.empty()) {
        std::fprintf(stderr, "lunduke-video-editor: %s\n", request.error.c_str());
        return 1;
    }
    if (request.list_presets) {
        for (const auto &p : lve::export_presets())
            std::printf("%-14s %s (%s)\n", p.id.c_str(), p.name.c_str(), p.detail.c_str());
        return 0;
    }
    if (!request.export_out.empty())
        return run_export(request);

    auto app = App::create();
    WindowOptions w;
    if (!request.items.empty())
        w.open = absolute(request.items.front());
    w.bench_out = request.bench;
    w.quality = request.quality;
    w.no_recovery = request.no_recovery || !request.bench.empty();
    app->set_options(w);
    // GApplication would reject file arguments without HANDLES_OPEN; we
    // handle them ourselves above.
    char *gtk_argv[] = {argv[0], nullptr};
    return app->run(1, gtk_argv);
}
