// SPDX-License-Identifier: GPL-3.0-or-later
// review-1 hardening: a Writer that fails to open frees its encoders (B4),
// text sizes from a file are bounded and render_text frees everything when
// it fails (B6), and huge clip times are refused before any arithmetic
// overflows (B7). Run under ASan/LSan/UBSan to catch the leaks and the
// overflow themselves.

#include "../src/engine/overlay_render.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <string>

using namespace lve;

namespace {
std::string tmpdir() {
    gchar *d = g_dir_make_tmp("lve-hard-XXXXXX", nullptr);
    std::string s = d;
    g_free(d);
    return s;
}

std::string project_xml(const std::string &start, const std::string &size) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<lve version=\"1\" width=\"1280\" height=\"720\" fps=\"30/1\" rate=\"48000\" next-id=\"20\" in=\"-1\" "
           "out=\"-1\">\n"
           "  <track id=\"1\" kind=\"video\" name=\"V1\" volume=\"1\" muted=\"0\" solo=\"0\" locked=\"0\" "
           "hidden=\"0\">\n  </track>\n"
           "  <track id=\"2\" kind=\"overlay\" name=\"T1\" volume=\"1\" muted=\"0\" solo=\"0\" locked=\"0\" "
           "hidden=\"0\">\n"
           "    <clip id=\"10\" kind=\"text\" name=\"T\" in=\"0\" out=\"2000000\" start=\"" +
           start +
           "\" length=\"0\" link=\"0\" pair=\"0\" fit=\"0\" x=\"80\" y=\"500\" scale=\"1\" opacity=\"1\" "
           "rotation=\"0\" volume=\"1\" transition=\"0\">\n"
           "      <text font=\"Sans\" size=\"" +
           size +
           "\" bold=\"1\" italic=\"0\" align=\"0\" color=\"#ffffffff\" outline=\"#ff000000\" "
           "outline-width=\"0\" shadow=\"1\" box=\"1\" box-color=\"#b4141a24\" accent=\"#ff4caf50\" "
           "padding=\"18\" anim-in=\"0\" anim-out=\"0\">Hi</text>\n"
           "    </clip>\n  </track>\n</lve>\n";
}

bool load_text(const std::string &dir, const std::string &xml, Project &p, std::string &err) {
    const std::string path = dir + "/p.lve";
    g_file_set_contents(path.c_str(), xml.c_str(), -1, nullptr);
    return load_project(path, p, &err);
}
}  // namespace

int main() {
    const std::string dir = tmpdir();

    // B7: huge or out-of-range clip times are refused cleanly.
    {
        Project p;
        std::string err;
        CHECK(load_text(dir, project_xml("0", "44"), p, err));
        for (const char *bad : {"9223372036854775000", "360000000001", "-5"}) {
            Project q;
            std::string e;
            CHECK(!load_text(dir, project_xml(bad, "44"), q, e));
            CHECK(e.find("bad range") != std::string::npos);
        }
    }

    // B6: text size from a file is bounded; render_text works at the bound.
    {
        Project p;
        std::string err;
        CHECK(load_text(dir, project_xml("0", "100000"), p, err));
        const Clip *c = p.clip(10);
        CHECK(c && c->text.size == 1000.0);
        CHECK(load_text(dir, project_xml("0", "nan"), p, err));
        c = p.clip(10);
        CHECK(c && c->text.size >= 4.0 && c->text.size <= 1000.0);
        CHECK(load_text(dir, project_xml("0", "0.001"), p, err));
        c = p.clip(10);
        CHECK(c && c->text.size == 4.0);
        TextStyle s;
        s.text = "Hi";
        s.size = 1000;
        FramePtr f = render_text(s, 1.0);
        CHECK(f && f->width > 0 && f->height > 0);
        // Far past the bound (an API caller, not a file): it may fail, but
        // must not leak (LSan) or crash.
        s.size = 100000;
        try {
            FramePtr g = render_text(s, 1.0);
        } catch (const std::exception &) {
        }
    }

    // B4: a Writer that can't open its file throws and frees its encoders.
    for (int i = 0; i < 3; ++i) {
        WriterOptions o;
        o.width = 320;
        o.height = 180;
        bool threw = false;
        try {
            Writer w(dir + "/no/such/folder/out.mp4", o);
        } catch (const std::exception &) {
            threw = true;
        }
        CHECK(threw);
    }

    g_remove((dir + "/p.lve").c_str());
    g_rmdir(dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
