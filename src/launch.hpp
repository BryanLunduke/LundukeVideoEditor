// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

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
           "      --version  print the version and exit\n";
}
