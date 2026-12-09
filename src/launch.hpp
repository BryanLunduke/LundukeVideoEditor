// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Command line, kept free of GTK so it can be checked without a display.
// `--` ends options. `--help`, `--version` and `--export` run without a
// window.

struct LaunchRequest {
    bool help = false;
    bool version = false;
    std::vector<std::string> items;  // project to open
    std::vector<std::string> unknown;
    std::string export_out;       // --export OUT: render the project, no window
    std::string preset = "youtube-1080p";
    bool list_presets = false;
    std::string quality;          // --quality full|half|quarter
    std::string bench;            // --bench FILE
    bool no_recovery = false;
    std::string error;
};

inline LaunchRequest parse_launch_args(int argc, char **argv) {
    LaunchRequest request;
    bool options = true;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!arg)
            continue;
        if (options && std::strcmp(arg, "--") == 0) {
            options = false;
            continue;
        }
        auto flag = [&](const char *name) { return options && std::strcmp(arg, name) == 0; };
        if (flag("--help") || flag("-h")) {
            request.help = true;
            continue;
        }
        if (flag("--version")) {
            request.version = true;
            continue;
        }
        if (flag("--list-presets")) {
            request.list_presets = true;
            continue;
        }
        if (flag("--no-recovery")) {
            request.no_recovery = true;
            continue;
        }
        auto value = [&](const char *name, std::string &out) {
            if (!flag(name))
                return false;
            if (i + 1 >= argc) {
                request.error = std::string(name) + " needs a value";
                return true;
            }
            out = argv[++i];
            return true;
        };
        if (value("--export", request.export_out) || value("--preset", request.preset) ||
            value("--quality", request.quality) || value("--bench", request.bench))
            continue;
        if (options && arg[0] == '-' && arg[1] != '\0') {
            request.unknown.emplace_back(arg);
            continue;
        }
        request.items.emplace_back(arg);
    }
    if (request.error.empty() && !request.quality.empty() && request.quality != "full" && request.quality != "half" &&
        request.quality != "quarter")
        request.error = "--quality must be full, half or quarter";
    if (request.error.empty() && !request.export_out.empty() && request.items.size() != 1)
        request.error = "--export needs exactly one PROJECT.lve";
    return request;
}

inline const char *launch_help_text() {
    return "Usage: lunduke-video-editor [OPTION]... [PROJECT.lve]\n"
           "A simple, fast video editor for LCOS.\n"
           "\n"
           "  -h, --help            show this help and exit\n"
           "      --version         print the version and exit\n"
           "      --export OUT      export PROJECT.lve to OUT without opening a window\n"
           "      --preset ID       export preset (default youtube-1080p; see --list-presets)\n"
           "      --list-presets    list the export presets and exit\n"
           "      --quality Q       preview quality: full, half (default) or quarter\n"
           "      --no-recovery     don't offer to recover autosaved work at start\n"
           "      --bench FILE      run the scripted preview bench on PROJECT.lve, write FILE, quit\n";
}
