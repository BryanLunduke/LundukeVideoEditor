// SPDX-License-Identifier: GPL-3.0-or-later
// Round 2: autosave XML and import probing run off the calling thread.
#include "../src/editor.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glibmm.h>
#include <glib.h>

#include <string>

using namespace lve;

static void pump_until(const std::function<bool()> &done, int ms = 8000) {
    const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
    while (!done() && g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);  // dispatchers need a context; gtkmm init
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-offth-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    const std::string path = dir + "/a.mp4";
    testmedia::make_video(path, 128, 72, 15, 30, [](int n, int x, int) { return 40 + n + (x & 7); });

    Editor ed;
    bool imported = false;
    std::string err;
    ed.import_async(path, [&](bool ok, std::string e) {
        imported = ok;
        err = e;
    });
    CHECK(ed.project.media_item(path) && ed.project.media_item(path)->pending);
    pump_until([&] { return imported || !err.empty(); });
    CHECK(imported);
    CHECK(ed.project.media_item(path) && !ed.project.media_item(path)->pending);
    CHECK(ed.project.media_item(path)->duration > 0);

    // A bad file reports an error and leaves no placeholder.
    bool failed = false;
    ed.import_async(dir + "/missing.mp4", [&](bool ok, std::string e) {
        failed = !ok && !e.empty();
    });
    pump_until([&] { return failed; });
    CHECK(failed);
    CHECK(!ed.project.media_item(dir + "/missing.mp4"));

    // Autosave writes off-thread; wait_autosave joins it.
    ed.project.touch();
    CHECK(ed.autosave() || ed.dirty());
    ed.wait_autosave();
    while (Glib::MainContext::get_default()->iteration(false)) {
    }
    const std::string auto_file = cache_dir("autosave");
    CHECK(g_file_test(auto_file.c_str(), G_FILE_TEST_IS_DIR));

    g_remove(path.c_str());
    return failures ? 1 : 0;
}
