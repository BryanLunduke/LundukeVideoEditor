// SPDX-License-Identifier: GPL-3.0-or-later
// parse_launch_args without a display.

#include "../src/launch.hpp"

#include <cstdio>

static int failures = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                            \
        }                                                                          \
    } while (0)

int main() {
    {
        char a0[] = "lve", a1[] = "--version";
        char *argv[] = {a0, a1, nullptr};
        const auto r = parse_launch_args(2, argv);
        CHECK(r.version && !r.help && r.items.empty());
    }
    {
        char a0[] = "lve", a1[] = "-h", a2[] = "a.lve", a3[] = "--", a4[] = "--odd.lve";
        char *argv[] = {a0, a1, a2, a3, a4, nullptr};
        const auto r = parse_launch_args(5, argv);
        CHECK(r.help);
        CHECK(r.items.size() == 2 && r.items[0] == "a.lve" && r.items[1] == "--odd.lve");
        CHECK(r.unknown.empty());
    }
    {
        char a0[] = "lve", a1[] = "--bogus";
        char *argv[] = {a0, a1, nullptr};
        const auto r = parse_launch_args(2, argv);
        CHECK(r.unknown.size() == 1);
    }
    return failures == 0 ? 0 : 1;
}
