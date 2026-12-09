// SPDX-License-Identifier: GPL-3.0-or-later
// Captions: reading and writing .srt, the captions track, drawing them in
// the track's style at the bottom of the picture, burning them into an
// export, and saving.

#include "../src/engine/captions.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <cstdio>

using namespace lve;

namespace {
constexpr Micros S = kSecond;

// Brightest luma in a box.
int peak(const AVFrame *f, int x0, int y0, int w, int h) {
    int m = 0;
    for (int y = y0; y < y0 + h; ++y)
        for (int x = x0; x < x0 + w; ++x)
            m = std::max<int>(m, f->data[0][y * f->linesize[0] + x]);
    return m;
}
}  // namespace

int main() {
    // ---- SRT in.
    const std::string srt = "\xef\xbb\xbf"
                            "1\r\n00:00:01,000 --> 00:00:02,500\r\nHello <i>there</i>\r\nSecond line\r\n\r\n"
                            "2\n00:00:02.000 --> 00:00:04,000\n{\\an8}Overlapping cue\n\n"
                            "x\nnot a cue\n\n"
                            "4\n00:00:05,000 --> 00:00:04,000\nends before it starts\n\n"
                            "5\n00:01:02,3 --> 00:01:03,45\nShort millis\n"
                            "6\n01:00:00,000 --> 01:00:01,000\nNo blank line before\n";
    int skipped = 0;
    auto cues = parse_srt(srt, &skipped);
    for (const auto &c : cues)
        std::printf("cue %s --> %s: %s\n", srt_time(c.start).c_str(), srt_time(c.end).c_str(), c.text.c_str());
    CHECK(cues.size() == 4);
    CHECK(skipped == 1);
    CHECK(cues[0].start == S && cues[0].end == 2 * S + S / 2);
    CHECK(cues[0].text == "Hello there\nSecond line");
    CHECK(cues[1].text == "Overlapping cue");
    CHECK(cues[2].start == 62 * S + 300000 && cues[2].end == 63 * S + 450000);
    CHECK(cues[3].start == 3600 * S && cues[3].text == "No blank line before");
    // ---- SRT out, and back.
    const std::string out = write_srt(cues);
    CHECK(out.find("1\n00:00:01,000 --> 00:00:02,500\nHello there\nSecond line\n\n") == 0);
    const auto again = parse_srt(out);
    CHECK(again.size() == cues.size());
    for (std::size_t i = 0; i < again.size() && i < cues.size(); ++i)
        CHECK(again[i].start == cues[i].start && again[i].end == cues[i].end && again[i].text == cues[i].text);

    // ---- Import into a project.
    Project p;
    p.width = 320;
    p.height = 180;
    p.add_track(TrackKind::Video, "Video 1");
    CHECK(import_captions(p, cues) == 4);
    const int ct = caption_track(p);
    CHECK(ct && p.track(ct)->captions && p.track(ct)->kind == TrackKind::Overlay);
    CHECK(p.validate().empty());
    // The overlap is cut where the next cue starts.
    const auto back = caption_cues(p);
    CHECK(back.size() == 4);
    CHECK(back[0].end == 2 * S);
    // Importing again lands only in the gaps.
    const int again_n = import_captions(p, {{S / 2, S + S / 2, "early"}});
    std::printf("second import: %d\n", again_n);
    CHECK(again_n == 1);
    CHECK(caption_cues(p).front().end == S);  // shortened up to the existing caption
    CHECK(p.validate().empty());

    // ---- Drawing: centred at the bottom, in the track's style.
    {
        Project q;
        q.width = 320;
        q.height = 180;
        q.add_track(TrackKind::Video, "Video 1");
        CHECK(import_captions(q, {{0, 2 * S, "Caption text"}}) == 1);
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        {
            Compositor comp(q, o);
            FramePtr f = comp.render(S / 2);
            const int bottom = peak(f.get(), 100, 140, 120, 30), top = peak(f.get(), 100, 5, 120, 30);
            const int left = peak(f.get(), 0, 140, 40, 30);
            std::printf("caption at bottom: %d, top %d, far left %d\n", bottom, top, left);
            CHECK(bottom > 200 && top < 40 && left < 40);
        }
        // Move to the top; bigger.
        q.track(caption_track(q))->caption_place = 1;
        q.track(caption_track(q))->caption_style.size = 60;
        q.touch();
        {
            Compositor comp(q, o);
            FramePtr f = comp.render(S / 2);
            const int bottom = peak(f.get(), 100, 140, 120, 30), top = peak(f.get(), 100, 5, 120, 30);
            std::printf("caption at top: bottom %d, top %d\n", bottom, top);
            CHECK(top > 200 && bottom < 40);
        }
        // A long line wraps inside the frame.
        q.track(caption_track(q))->clips[0].text.text =
            "A much longer caption that will certainly not fit on one line of a small frame";
        q.touch();
        {
            Compositor comp(q, o);
            FramePtr f = comp.render(S / 2);
            CHECK(peak(f.get(), 0, 0, 8, 180) < 40 && peak(f.get(), 312, 0, 8, 180) < 40);  // nothing at the edges
        }
        // Saved and opened again: still a captions track with its style.
        const std::string x = project_to_xml(q, "/tmp");
        CHECK(x.find("version=\"2\"") != std::string::npos);
        Project r;
        std::string err;
        CHECK(project_from_xml(x, "/tmp", r, &err));
        const Track *rt = r.track(caption_track(r));
        CHECK(rt && rt->caption_place == 1 && rt->caption_style.size == 60);
        CHECK(caption_cues(r).size() == 1);

        // ---- Burned into an export (and left out when the track is hidden).
        const std::string dir = testmedia::temp_dir("lve-captions-XXXXXX");
        q.track(caption_track(q))->caption_place = 0;
        q.track(caption_track(q))->clips[0].text.text = "Burned in";
        q.touch();
        for (bool hidden : {false, true}) {
            q.track(caption_track(q))->hidden = hidden;
            q.touch();
            ExportSettings es;
            es.path = dir + (hidden ? "/hidden.mp4" : "/burned.mp4");
            es.speed = "ultrafast";
            es.audio = false;
            const ExportResult res = export_project(q, es);
            CHECK(res.ok);
            VideoSource src(es.path);
            const AVFrame *f = src.frame_at(S);
            const int bottom = f ? peak(f, 100, 140, 120, 30) : 0;
            std::printf("export (%s): bottom peak %d\n", hidden ? "hidden" : "shown", bottom);
            CHECK(hidden ? bottom < 50 : bottom > 180);
            g_remove(es.path.c_str());
        }
        g_rmdir(dir.c_str());
    }
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
