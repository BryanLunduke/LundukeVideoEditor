// SPDX-License-Identifier: GPL-3.0-or-later
// .lve files: everything round-trips; bad, newer and damaged files are
// refused; moved projects find media by relative path; saves are atomic.

#include "../src/engine/effects.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <string>

using namespace lve;

namespace {
std::string tmpdir() {
    gchar *d = g_dir_make_tmp("lve-io-XXXXXX", nullptr);
    std::string s = d;
    g_free(d);
    return s;
}
void touch_file(const std::string &p) { g_file_set_contents(p.c_str(), "x", 1, nullptr); }
std::string read(const std::string &p) {
    gchar *c = nullptr;
    gsize n = 0;
    if (!g_file_get_contents(p.c_str(), &c, &n, nullptr))
        return "";
    std::string s(c, n);
    g_free(c);
    return s;
}
}  // namespace

int main() {
    const Micros S = kSecond;
    const std::string dir = tmpdir();
    const std::string media_dir = dir + "/media";
    g_mkdir(media_dir.c_str(), 0755);
    const std::string vid = media_dir + "/clip one & \"two\" <3>.mp4";
    const std::string logo = media_dir + "/logo.png";
    touch_file(vid);
    touch_file(logo);

    Project p;
    p.width = 1280;
    p.height = 720;
    p.fps_num = 30000;
    p.fps_den = 1001;
    p.in_point = 2 * S;
    p.out_point = 9 * S;
    const int v = p.add_track(TrackKind::Video, "V1");
    const int t = p.add_track(TrackKind::Overlay, "Titles");
    const int a = p.add_track(TrackKind::Audio, "A1");
    p.track(a)->volume = 0.5;
    p.track(a)->solo = true;
    p.track(v)->locked = false;
    MediaItem m;
    m.path = vid;
    m.name = "clip one";
    m.duration = 20 * S;
    m.width = 1920;
    m.height = 1080;
    m.fps = 29.97;
    m.has_audio = m.has_video = true;
    m.codecs = "H.264 + AAC";
    p.add_media(m);

    Clip c;
    c.path = vid;
    c.name = "Clip <one>";
    c.in = S;
    c.out = 6 * S;
    c.start = 0;
    c.source_length = 20 * S;
    c.effects.push_back(make_effect("brightness"));
    c.effects.back().params["brightness"] = 0.25;
    c.effects.push_back(make_effect("vignette"));
    c.effects.back().enabled = false;
    const int cv = p.add_clip(v, c);
    Clip ca = c;
    ca.volume = 1.5;
    ca.effects = {make_effect("eq")};
    const int caid = p.add_clip(a, ca);
    p.link(cv, caid);
    Clip c2 = c;
    c2.start = 5 * S;
    c2.in = 8 * S;
    c2.out = 12 * S;
    c2.effects.clear();
    const int cv2 = p.add_clip(v, c2);
    CHECK(p.set_transition(cv2, S / 2) == S / 2);

    Clip txt;
    txt.kind = ClipKind::Text;
    txt.fit = false;
    txt.name = "Title";
    txt.text.text = "Hello & <world>\nSecond \"line\"";
    txt.text.font = "Serif";
    txt.text.size = 61.5;
    txt.text.italic = true;
    txt.text.align = 2;
    txt.text.color = 0x80ff0000;
    txt.text.anim_in = TextAnim::SlideUp;
    txt.text.anim_out = TextAnim::None;
    txt.xf.x = 100.5;
    txt.xf.y = -20;
    txt.xf.scale = 1.25;
    txt.xf.rotation = 12;
    txt.xf.opacity = 0.75;
    txt.out = 3 * S;
    txt.start = S;
    const int ct = p.add_clip(t, txt);
    Clip img;
    img.kind = ClipKind::Image;
    img.path = logo;
    img.fit = false;
    img.out = 2 * S;
    img.start = 4 * S;
    p.add_clip(t, img);
    p.add_marker(3 * S, "Intro <end>");
    CHECK(p.validate().empty());

    const std::string file = dir + "/proj.lve";
    std::string error;
    CHECK(save_project(p, file, &error));
    CHECK(error.empty());

    Project q;
    std::vector<std::string> missing;
    CHECK(load_project(file, q, &error, &missing));
    CHECK(missing.empty());
    CHECK(q.width == 1280 && q.height == 720 && q.fps_num == 30000 && q.fps_den == 1001);
    CHECK(q.in_point == 2 * S && q.out_point == 9 * S);
    CHECK(q.tracks.size() == 3 && q.tracks[1].kind == TrackKind::Overlay);
    CHECK(q.track(a)->volume == 0.5 && q.track(a)->solo);
    CHECK(q.media.size() == 1 && q.media[0].codecs == "H.264 + AAC" && q.media[0].width == 1920);
    const Clip *qc = q.clip(cv);
    CHECK(qc && qc->name == "Clip <one>" && qc->in == S && qc->out == 6 * S && qc->link == caid);
    CHECK(qc && qc->effects.size() == 2 && qc->effects[0].params.at("brightness") == 0.25 && !qc->effects[1].enabled);
    CHECK(q.clip(caid) && q.clip(caid)->volume == 1.5 && q.clip(caid)->link == cv);
    CHECK(q.clip(cv2) && q.clip(cv2)->transition == S / 2);
    const Clip *qt = q.clip(ct);
    CHECK(qt && qt->text.text == txt.text.text && qt->text.font == "Serif" && qt->text.size == 61.5);
    CHECK(qt && qt->text.italic && qt->text.align == 2 && qt->text.color == 0x80ff0000);
    CHECK(qt && qt->text.anim_in == TextAnim::SlideUp && qt->text.anim_out == TextAnim::None);
    CHECK(qt && qt->xf.x == 100.5 && qt->xf.y == -20 && qt->xf.scale == 1.25 && qt->xf.rotation == 12);
    CHECK(qt && qt->xf.opacity == 0.75 && !qt->fit);
    CHECK(q.markers.size() == 1 && q.markers[0].name == "Intro <end>");
    CHECK(q.validate().empty());
    // New ids never collide with loaded ones.
    CHECK(q.next_id() > ct);
    // Saving the loaded project gives the same file.
    const std::string file2 = dir + "/proj2.lve";
    CHECK(save_project(q, file2, &error));
    CHECK(project_to_xml(q, dir) == project_to_xml(p, dir));

    // Moving the project folder: media found through relative paths.
    const std::string moved = dir + "-moved";
    CHECK(g_rename(dir.c_str(), moved.c_str()) == 0);
    Project r;
    CHECK(load_project(moved + "/proj.lve", r, &error, &missing));
    CHECK(missing.empty());
    CHECK(r.clip(cv) && r.clip(cv)->path == moved + "/media/clip one & \"two\" <3>.mp4");
    CHECK(g_rename(moved.c_str(), dir.c_str()) == 0);

    // Missing media is reported, and the clips stay.
    g_remove(logo.c_str());
    Project s;
    CHECK(load_project(file, s, &error, &missing));
    CHECK(missing.size() == 1 && missing[0] == logo);
    CHECK(s.layers_at(4 * S + 1).size() >= 1);

    // Damaged, empty, newer and invalid files are refused with a reason.
    const std::string bad = dir + "/bad.lve";
    g_file_set_contents(bad.c_str(), "<lve version=\"1\"><track", -1, nullptr);
    Project b;
    error.clear();
    CHECK(!load_project(bad, b, &error));
    CHECK(!error.empty());
    g_file_set_contents(bad.c_str(), "", 0, nullptr);
    CHECK(!load_project(bad, b, &error));
    g_file_set_contents(bad.c_str(), "<lve version=\"99\" width=\"1920\" height=\"1080\" fps=\"30/1\"></lve>", -1, nullptr);
    error.clear();
    CHECK(!load_project(bad, b, &error));
    CHECK(error.find("newer") != std::string::npos);
    // Overlapping clips (a hand-edited file) fail validation.
    std::string xml = read(file);
    const auto pos = xml.find("start=\"5000000\"");
    CHECK(pos != std::string::npos);
    if (pos != std::string::npos) {
        xml.replace(pos, 15, "start=\"1000000\"");
        g_file_set_contents(bad.c_str(), xml.c_str(), -1, nullptr);
        CHECK(!load_project(bad, b, &error));
    }
    CHECK(!load_project(dir + "/nope.lve", b, &error));

    // A failed save leaves the old file as it was.
    const std::string before = read(file);
    CHECK(!save_project(p, dir + "/no-such-dir/x.lve", &error));
    CHECK(read(file) == before);

    // Clean up.
    for (const char *f : {"/proj.lve", "/proj2.lve", "/bad.lve"})
        g_remove((dir + f).c_str());
    g_remove(vid.c_str());
    g_rmdir(media_dir.c_str());
    g_rmdir(dir.c_str());
    return failures == 0 ? 0 : 1;
}
