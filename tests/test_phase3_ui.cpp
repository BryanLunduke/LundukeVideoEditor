// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3 UI: media bin folders, list view, sort, inspector pan/normalize,
// Simple mode still shows everyday effects.

#include "../src/editor.hpp"
#include "../src/engine/effects.hpp"
#include "../src/ui/inspector.hpp"
#include "../src/ui/media_bin.hpp"
#include "../src/ui/widgets.hpp"
#include "check.hpp"

#include <gtkmm.h>

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace lve;

int main(int argc, char **argv) {
    const std::string cfg = std::string("/tmp/lve-phase3-ui-") + std::to_string(getpid());
    g_mkdir_with_parents(cfg.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", cfg.c_str(), 1);

    Gtk::Main kit(argc, argv);

    Editor ed;
    MediaItem m;
    m.path = "/tmp/phase3-ui.mp4";
    m.name = "Clip A";
    m.duration = 2 * kSecond;
    m.type = MediaType::Video;
    m.width = 1920;
    m.height = 1080;
    ed.project.add_media(m);
    MediaItem n = m;
    n.path = "/tmp/phase3-ui-b.wav";
    n.name = "Clip B";
    n.type = MediaType::Audio;
    ed.project.add_media(n);

    MediaBin bin(ed);
    CHECK(bin.current_folder() == 0);
    CHECK(!bin.list_view());
    CHECK(bin.sort_key() == "name");

    const int folder = ed.project.add_folder("Interviews");
    CHECK(folder);
    CHECK(ed.project.move_media_to_folder(m.path, folder));
    CHECK(ed.project.set_media_favorite(n.path, true));
    CHECK(ed.project.set_media_label(n.path, 4));
    bin.refresh();
    CHECK(ed.project.media_item(m.path)->folder == folder);
    CHECK(ed.project.media_item(n.path)->favorite);
    CHECK(ed.project.rename_folder(folder, "Talking heads"));
    CHECK(ed.project.folder(folder)->name == "Talking heads");

    Inspector inspector(ed);
    inspector.set_simple_mode(true);
    CHECK(inspector.simple_mode());
    CHECK(effect_info("chroma") && effect_info("blurfill") && effect_info("compress"));

    const int a = ed.project.add_track(TrackKind::Audio, "A1");
    Clip c;
    c.path = n.path;
    c.in = 0;
    c.out = kSecond;
    c.source_length = kSecond;
    const int id = ed.project.add_clip(a, c);
    ed.select(id);
    CHECK(ed.edit("Clip pan", [id](Project &p) {
        p.clip(id)->pan = -0.5;
        return true;
    }));
    CHECK(std::fabs(ed.project.clip(id)->pan + 0.5) < 1e-9);
    ed.undo();
    CHECK(std::fabs(ed.project.clip(id)->pan) < 1e-9);

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
