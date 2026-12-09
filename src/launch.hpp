// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Command line, kept free of GTK so it can be checked without a display.
// `--` ends options. `--help` and `--version` are handled before any window.

struct LaunchRequest {
    bool help = false;
    bool version = false;
    std::vector<std::string> items;
    std::vector<std::string> unknown;
    // Engine spike (development only): load the sample project from DIR.
    std::string spike_dir;
    std::string spike_quality = "half";
    bool spike_proxies = false;
    bool spike_play = false;
    double spike_start = 0;
    std::string spike_bench;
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
        if (options && (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0)) {
            request.help = true;
            continue;
        }
        if (options && std::strcmp(arg, "--version") == 0) {
            request.version = true;
            continue;
        }
        // --spike DIR [--quality full|half] [--proxies] [--start S] [--play] [--bench FILE]
        auto value = [&](const char *name, std::string &out) {
            if (!options || std::strcmp(arg, name) != 0)
                return false;
            if (i + 1 >= argc) {
                request.error = std::string(name) + " needs a value";
                return true;
            }
            out = argv[++i];
            return true;
        };
        std::string start;
        if (value("--spike", request.spike_dir) || value("--quality", request.spike_quality) ||
            value("--bench", request.spike_bench))
            continue;
        if (value("--start", start)) {
            request.spike_start = std::atof(start.c_str());
            continue;
        }
        if (options && std::strcmp(arg, "--proxies") == 0) {
            request.spike_proxies = true;
            continue;
        }
        if (options && std::strcmp(arg, "--play") == 0) {
            request.spike_play = true;
            continue;
        }
        if (options && arg[0] == '-' && arg[1] != '\0') {
            request.unknown.emplace_back(arg);
            continue;
        }
        request.items.emplace_back(arg);
    }
    return request;
}

inline const char *launch_help_text() {
    return "Usage: lunduke-video-editor [OPTION]... [PROJECT.lve]\n"
           "A simple, fast video editor for LCOS.\n"
           "\n"
           "  -h, --help     show this help and exit\n"
           "      --version  print the version and exit\n"
           "\n"
           "Engine spike (development):\n"
           "      --spike DIR          open the sample project made by `lve-spike samples DIR`\n"
           "      --quality full|half  preview quality (default half)\n"
           "      --proxies            preview from the 960x540 proxies\n"
           "      --start SECONDS      start position\n"
           "      --play               start playing\n"
           "      --bench FILE         run the scripted preview bench, write FILE, quit\n";
}
