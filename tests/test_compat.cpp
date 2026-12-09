// SPDX-License-Identifier: GPL-3.0-or-later
// Projects saved by 0.1 and 0.2 still open, and still save in a form those
// versions can read when no new feature is used. The 0.1 and 0.2 files in
// tests/data were written by those versions' own code (with an extra
// Volume (dB) effect, the old second volume control).

#include "../src/engine/project_io.hpp"
#include "check.hpp"

#include <glib.h>

#include <cmath>
#include <cstdio>
#include <string>

using namespace lve;

static std::string read(const std::string &path) {
    gchar *data = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(path.c_str(), &data, &len, nullptr))
        return {};
    std::string s(data, len);
    g_free(data);
    return s;
}

int main(int argc, char **argv) {
    const std::string dir = argc > 1 ? argv[1] : "tests/data";
    for (const char *name : {"project-v0.1.lve", "project-v0.2.lve", "desk-tour-v0.2.lve"}) {
        const std::string xml = read(dir + "/" + name);
        CHECK(!xml.empty());
        Project p;
        std::string err;
        std::vector<std::string> missing;
        const bool ok = project_from_xml(xml, dir, p, &err, &missing);
        std::printf("%s: %s, %zu tracks, %.1f s, %zu missing\n", name, ok ? "opens" : err.c_str(), p.tracks.size(),
                    double(p.duration()) / kSecond, missing.size());
        CHECK(ok);
        CHECK(p.duration() > 0);
        CHECK(p.validate().empty());
        int clips = 0;
        for (const auto &t : p.tracks)
            for (const auto &c : t.clips) {
                ++clips;
                CHECK(c.speed == 1.0 && c.hold == 0 && c.keys.empty());
                CHECK(!c.effect("volume"));  // folded into the clip volume
            }
        CHECK(clips > 5);
        // Saved again with nothing new: still format 1.
        const std::string again = project_to_xml(p, dir);
        CHECK(again.find("<lve version=\"1\"") != std::string::npos);
        Project q;
        CHECK(project_from_xml(again, dir, q, &err));
        CHECK(project_to_xml(q, dir) == again);
        if (std::string(name) != "desk-tour-v0.2.lve") {
            // The audio clip with volume 50 % and a +6 dB effect: one control at ~100 %.
            bool found = false;
            for (const auto &t : p.tracks)
                if (t.kind == TrackKind::Audio && !t.clips.empty()) {
                    std::printf("  folded volume: %.4f\n", t.clips[0].volume);
                    CHECK(std::fabs(t.clips[0].volume - 0.5 * std::pow(10.0, 6.0 / 20)) < 1e-6);
                    found = true;
                    break;
                }
            CHECK(found);
        }
    }
    // A future format is refused with a clear message.
    {
        Project p;
        std::string err;
        CHECK(!project_from_xml("<lve version=\"99\" width=\"64\" height=\"36\"></lve>", dir, p, &err));
        std::printf("future format: %s\n", err.c_str());
        CHECK(err.find("newer version") != std::string::npos);
    }
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
