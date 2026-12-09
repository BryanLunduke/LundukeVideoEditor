// SPDX-License-Identifier: GPL-3.0-or-later

#include "application.hpp"
#include "launch.hpp"

#include <clocale>
#include <cstdio>

#ifndef LVE_VERSION
#define LVE_VERSION "0.1.0"
#endif

int main(int argc, char **argv) {
    // Media libraries parse and print numbers with the C locale.
    std::setlocale(LC_NUMERIC, "C");

    // Help and version must not create a window or need a display.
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

    auto app = App::create();
    // GApplication would reject our file arguments without HANDLES_OPEN, and
    // the skeleton does not open projects yet.
    char *gtk_argv[] = {argv[0], nullptr};
    return app->run(1, gtk_argv);
}
