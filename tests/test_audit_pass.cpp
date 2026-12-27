// SPDX-License-Identifier: GPL-3.0-or-later
// Confirmed 1.1.0 test-pass regressions: smart-copy cancel, failed import
// dirty state, title wrap + .lve persistence, missing output LUT.

#include "../src/editor.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/grade.hpp"
#include "../src/engine/overlay_render.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <gtkmm.h>
#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <functional>
#include <string>

using namespace lve;

namespace {

constexpr Micros S = kSecond;

void pump_until(const std::function<bool()> &done, int ms = 8000) {
    const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
    while (!done() && g_get_monotonic_time() < end) {
        while (Glib::MainContext::get_default()->iteration(false)) {
        }
        g_usleep(2000);
    }
}

Clip media_clip(const std::string &path, Micros in, Micros out, Micros start, Micros len) {
    Clip c;
    c.path = path;
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = len;
    c.name = "clip";
    return c;
}

int luma_at(const AVFrame *f, int x, int y) {
    if (!f || x < 0 || y < 0 || x >= f->width || y >= f->height)
        return 0;
    const unsigned char *p = f->data[0] + y * f->linesize[0] + x * 4;
    return (int(p[0]) + int(p[1]) + int(p[2])) / 3;
}

}  // namespace

int main(int argc, char **argv) {
    Gtk::Main kit(argc, argv);
    (void)kit;
    const std::string dir = testmedia::temp_dir("lve-audit-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);
    g_mkdir((dir + "/cache").c_str(), 0755);

    const std::string src = dir + "/clip.mp4";
    testmedia::make_video(src, 160, 90, 45, 15, [](int n, int x, int y) { return 40 + n + ((x + y) & 15); }, 0, true);

    Project copy;
    copy.width = 160;
    copy.height = 90;
    copy.fps_num = 15;
    const int vt = copy.add_track(TrackKind::Video, "V1");
    copy.add_clip(vt, media_clip(src, 0, 3 * S, 0, 3 * S));
    copy.touch();

    // The same timeline must stream-copy when nothing cancels, otherwise the
    // cancel cases below would only exercise the re-encode path.
    {
        ExportSettings es;
        es.path = dir + "/copy.mp4";
        es.audio = true;
        es.captions = CaptionExport::None;
        es.chapters = false;
        const ExportResult r = export_project(copy, es);
        std::printf("smart-copy baseline ok=%d smart=%d frames=%ld err=%s\n", int(r.ok), int(r.smart_copy), r.frames,
                    r.error.c_str());
        CHECK(r.ok);
        CHECK(r.smart_copy);
        CHECK(g_file_test(es.path.c_str(), G_FILE_TEST_EXISTS));
    }

    // Smart-copy cancel mid-run: abort, do not fall through to a re-encode
    // that writes the output. A 3 s / 15 fps re-encode would call progress
    // dozens of times; smart-copy reports a handful of span updates.
    {
        ExportSettings es;
        es.path = dir + "/mid.mp4";
        es.audio = true;
        es.captions = CaptionExport::None;
        es.chapters = false;
        int calls = 0;
        es.progress = [&](double f) {
            ++calls;
            return f < 0.35;
        };
        const ExportResult r = export_project(copy, es);
        std::printf("smart-copy mid cancel ok=%d cancelled=%d smart=%d calls=%d err=%s\n", int(r.ok), int(r.cancelled),
                    int(r.smart_copy), calls, r.error.c_str());
        CHECK(!r.ok);
        CHECK(r.cancelled);
        CHECK(!g_file_test(es.path.c_str(), G_FILE_TEST_EXISTS));
        CHECK(calls >= 1);
        CHECK(calls <= 4);
    }

    // Cancel at f = 1.0: progress(1) returning false is a cancel, and the
    // finished temp file must not be renamed into place. A fall-through
    // re-encode would keep calling progress for every frame.
    {
        ExportSettings es;
        es.path = dir + "/end.mp4";
        es.audio = true;
        es.captions = CaptionExport::None;
        es.chapters = false;
        int calls = 0;
        es.progress = [&](double f) {
            ++calls;
            return f < 0.999;
        };
        const ExportResult r = export_project(copy, es);
        std::printf("smart-copy end cancel ok=%d cancelled=%d smart=%d calls=%d err=%s\n", int(r.ok), int(r.cancelled),
                    int(r.smart_copy), calls, r.error.c_str());
        CHECK(!r.ok);
        CHECK(r.cancelled);
        CHECK(!g_file_test(es.path.c_str(), G_FILE_TEST_EXISTS));
        CHECK(calls >= 1);
        CHECK(calls <= 4);
    }

    // Failed import leaves a clean saved project clean.
    {
        Editor ed;
        ed.reset();
        const std::string proj = dir + "/clean.lve";
        std::string err;
        CHECK(ed.save(proj, &err));
        CHECK(!ed.dirty());
        const auto rev = ed.project.revision();
        bool finished = false;
        bool ok_import = true;
        ed.import_async(dir + "/missing-not-media.mp4", [&](bool ok, std::string) {
            ok_import = ok;
            finished = true;
        });
        pump_until([&] { return finished; });
        std::printf("failed import finished=%d ok=%d dirty=%d rev %llu -> %llu media=%zu\n", int(finished),
                    int(ok_import), int(ed.dirty()), (unsigned long long)rev,
                    (unsigned long long)ed.project.revision(), ed.project.media.size());
        CHECK(finished);
        CHECK(!ok_import);
        CHECK(ed.project.media.empty());
        CHECK(!ed.dirty());
        CHECK(ed.project.revision() == rev);
        CHECK(ed.history.undo_size() == 0);
    }

    // Long title lines wrap inside the frame; wrap round-trips through .lve.
    {
        Project p;
        p.width = 1280;
        p.height = 720;
        const int ot = p.add_track(TrackKind::Overlay, "Titles");
        Clip title;
        title.kind = ClipKind::Text;
        title.fit = false;
        title.start = 0;
        title.out = 3 * S;
        title.text.text = "This is a very long title line that would overflow the picture without wrapping";
        title.text.size = 48;
        title.text.align = 1;
        title.text = framed_text(title.text, p.width);
        title.xf.x = 8;
        title.xf.y = 24;
        title.name = "Title";
        CHECK(title.text.wrap > 0);
        p.add_clip(ot, title);
        p.touch();

        TextStyle framed = framed_text(title.text, p.width);
        int tw = 0, th = 0;
        text_size(framed, 1.0, tw, th);
        std::printf("wrapped title size %dx%d wrap=%d frame=%dx%d\n", tw, th, framed.wrap, p.width, p.height);
        CHECK(tw <= p.width);
        CHECK(th <= p.height);
        CHECK(th > 80);  // the long line wrapped onto more than one line
        CHECK(tw <= framed.wrap + title.text.padding * 2 + 16);

        CompositorOptions co;
        co.out_format = AV_PIX_FMT_RGBA;
        Compositor comp(p, co);
        FramePtr frame = comp.render(S);
        CHECK(frame);
        int edge = 0;
        if (frame) {
            for (int y = 0; y < frame->height; ++y) {
                if (luma_at(frame.get(), 0, y) > 40 || luma_at(frame.get(), frame->width - 1, y) > 40)
                    ++edge;
            }
            for (int x = 0; x < frame->width; ++x) {
                if (luma_at(frame.get(), x, 0) > 40 || luma_at(frame.get(), x, frame->height - 1) > 40)
                    ++edge;
            }
        }
        std::printf("title edge hits %d\n", edge);
        CHECK(edge == 0);

        const std::string file = dir + "/title.lve";
        std::string error;
        CHECK(save_project(p, file, &error));
        Project q;
        CHECK(load_project(file, q, &error, nullptr));
        const Clip *loaded = nullptr;
        for (const auto &tr : q.tracks)
            for (const auto &c : tr.clips)
                if (c.kind == ClipKind::Text)
                    loaded = &c;
        CHECK(loaded);
        CHECK(loaded && loaded->text.wrap == title.text.wrap);
        CHECK(loaded && loaded->text.text == title.text.text);

        // Older files without a wrap attribute still load (wrap stays 0).
        gchar *xml = nullptr;
        gsize n = 0;
        CHECK(g_file_get_contents(file.c_str(), &xml, &n, nullptr));
        std::string body = xml ? xml : "";
        g_free(xml);
        const auto pos = body.find(" wrap=\"");
        CHECK(pos != std::string::npos);
        if (pos != std::string::npos) {
            const auto end = body.find('"', pos + 7);
            body.erase(pos, end - pos + 1);
            const std::string old = dir + "/title-old.lve";
            g_file_set_contents(old.c_str(), body.c_str(), gssize(body.size()), nullptr);
            Project oldp;
            CHECK(load_project(old, oldp, &error, nullptr));
            const Clip *oldc = nullptr;
            for (const auto &tr : oldp.tracks)
                for (const auto &c : tr.clips)
                    if (c.kind == ClipKind::Text)
                        oldc = &c;
            CHECK(oldc && oldc->text.wrap == 0);
            TextStyle def = framed_text(oldc->text, oldp.width);
            CHECK(def.wrap > 0);
        }
    }

    // Missing / unreadable output LUT is detected.
    {
        std::string err;
        CHECK(lut_readable("", &err));
        CHECK(!lut_readable(dir + "/no-such.cube", &err));
        CHECK(!err.empty());
        const std::string junk = dir + "/bad.cube";
        g_file_set_contents(junk.c_str(), "not a lut\n", 10, nullptr);
        err.clear();
        CHECK(!lut_readable(junk, &err));
        CHECK(!err.empty());

        Project p = copy;
        p.output_lut = dir + "/no-such.cube";
        ExportSettings es;
        es.path = dir + "/lut.mp4";
        es.captions = CaptionExport::None;
        es.chapters = false;
        es.lut_from_project = true;
        const ExportResult r = export_project(p, es);
        std::printf("missing lut ok=%d err=%s\n", int(r.ok), r.error.c_str());
        CHECK(!r.ok);
        CHECK(r.error.find("LUT") != std::string::npos);
        CHECK(!g_file_test(es.path.c_str(), G_FILE_TEST_EXISTS));
    }

    return failures ? 1 : 0;
}
