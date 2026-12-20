// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4: export queue and user presets, soft subtitles and WebVTT,
// MP4/MKV chapters, minimap mapping, motion tracking, rolling/crawling
// credits, and smooth slow-motion wiring.

#include "../src/editor.hpp"
#include "../src/engine/captions.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/conform.hpp"
#include "../src/engine/export_queue.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/minimap.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/tracker.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" {
#include <libavformat/avformat.h>
}

using namespace lve;

namespace {

constexpr Micros S = kSecond;

int peak(const AVFrame *f, int x0, int y0, int w, int h) {
    int m = 0;
    for (int y = y0; y < y0 + h && y < f->height; ++y)
        for (int x = x0; x < x0 + w && x < f->width; ++x)
            m = std::max<int>(m, f->data[0][y * f->linesize[0] + x]);
    return m;
}

int bright_centroid_y(const AVFrame *f) {
    long sy = 0, n = 0;
    for (int y = 0; y < f->height; ++y)
        for (int x = 0; x < f->width; ++x)
            if (f->data[0][y * f->linesize[0] + x] > 80) {
                sy += y;
                ++n;
            }
    return n ? int(sy / n) : -1;
}

int bright_centroid_x(const AVFrame *f) {
    long sx = 0, n = 0;
    for (int y = 0; y < f->height; ++y)
        for (int x = 0; x < f->width; ++x)
            if (f->data[0][y * f->linesize[0] + x] > 80) {
                sx += x;
                ++n;
            }
    return n ? int(sx / n) : -1;
}

Project tiny_project(const std::string &media) {
    Project p;
    p.width = 160;
    p.height = 90;
    p.fps_num = 10;
    p.fps_den = 1;
    const int vt = p.add_track(TrackKind::Video, "Video 1");
    Clip c;
    c.path = media;
    c.in = 0;
    c.out = S;
    c.start = 0;
    c.source_length = S;
    c.name = "clip";
    p.add_clip(vt, c);
    return p;
}

}  // namespace

int main() {
    const std::string cfg = std::string("/tmp/lve-phase4-") + std::to_string(getpid());
    g_mkdir_with_parents(cfg.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", cfg.c_str(), 1);

    const std::string dir = testmedia::temp_dir("lve-phase4-media-XXXXXX");
    const std::string media = dir + "/clip.mp4";
    testmedia::make_video(media, 160, 90, 10, 10, [](int, int x, int y) { return 40 + (x + y) % 40; });

    // ---- WebVTT parse / write.
    {
        const std::string vtt = "WEBVTT\n\n1\n00:00:01.000 --> 00:00:02.500\nHello there\n\n"
                                "00:03.000 --> 00:04.250\nNo hours\n";
        int skipped = 0;
        auto cues = parse_vtt(vtt, &skipped);
        CHECK(cues.size() == 2);
        CHECK(cues[0].start == S && cues[0].end == 2 * S + S / 2);
        CHECK(cues[0].text == "Hello there");
        CHECK(cues[1].start == 3 * S && cues[1].text == "No hours");
        const std::string back = write_vtt(cues);
        CHECK(back.find("WEBVTT") == 0);
        auto again = parse_captions(back, "out.vtt");
        CHECK(again.size() == 2 && again[1].text == "No hours");
        auto srt = parse_captions(write_srt(cues), "out.srt");
        CHECK(srt.size() == 2);
        std::printf("webvtt: %zu cues, round-trip %zu\n", cues.size(), again.size());
    }

    // ---- Soft subtitle mux (MP4 mov_text, MKV srt, WebM webvtt).
    {
        Project p = tiny_project(media);
        CHECK(import_captions(p, {{0, S / 2, "Soft caption"}}) == 1);
        auto check_sub = [&](const std::string &path, const char *want) {
            ExportSettings es;
            es.path = path;
            es.speed = "ultrafast";
            es.audio = false;
            es.captions = CaptionExport::Soft;
            es.chapters = false;
            const ExportResult r = export_project(p, es);
            CHECK(r.ok);
            AVFormatContext *fmt = nullptr;
            CHECK(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) >= 0);
            CHECK(avformat_find_stream_info(fmt, nullptr) >= 0);
            bool found = false;
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                    found = true;
                    const char *name = avcodec_get_name(fmt->streams[i]->codecpar->codec_id);
                    std::printf("soft %s: subtitle codec %s\n", path.c_str(), name);
                    CHECK(std::string(name).find(want) != std::string::npos ||
                          (std::string(want) == "mov_text" && fmt->streams[i]->codecpar->codec_id == AV_CODEC_ID_MOV_TEXT) ||
                          (std::string(want) == "subrip" && (fmt->streams[i]->codecpar->codec_id == AV_CODEC_ID_SUBRIP ||
                                                            fmt->streams[i]->codecpar->codec_id == AV_CODEC_ID_TEXT)) ||
                          (std::string(want) == "webvtt" && fmt->streams[i]->codecpar->codec_id == AV_CODEC_ID_WEBVTT));
                }
            }
            CHECK(found);
            avformat_close_input(&fmt);
        };
        check_sub(dir + "/soft.mp4", "mov_text");
        check_sub(dir + "/soft.mkv", "subrip");
        // Soft-only export should not burn the caption into the picture.
        {
            VideoSource src(dir + "/soft.mp4");
            const AVFrame *f = src.frame_at(S / 4);
            CHECK(f);
            const int bottom = peak(f, 20, 60, 120, 25);
            std::printf("soft export bottom peak %d (no burn-in)\n", bottom);
            CHECK(bottom < 160);
        }
    }

    // ---- Chapter markers round-trip.
    {
        Project p = tiny_project(media);
        p.add_marker(0, "Open");
        p.add_marker(S / 2, "Middle");
        for (const char *ext : {"mp4", "mkv"}) {
            ExportSettings es;
            es.path = dir + "/chap." + ext;
            es.speed = "ultrafast";
            es.audio = false;
            es.chapters = true;
            es.captions = CaptionExport::None;
            CHECK(export_project(p, es).ok);
            AVFormatContext *fmt = nullptr;
            CHECK(avformat_open_input(&fmt, es.path.c_str(), nullptr, nullptr) >= 0);
            CHECK(avformat_find_stream_info(fmt, nullptr) >= 0);
            std::printf("%s chapters: %u\n", ext, fmt->nb_chapters);
            CHECK(fmt->nb_chapters >= 2);
            auto title_of = [](AVChapter *ch) -> const char * {
                if (!ch)
                    return "";
                AVDictionaryEntry *e = av_dict_get(ch->metadata, "title", nullptr, 0);
                return e ? e->value : "";
            };
            const char *t0 = title_of(fmt->chapters[0]);
            const char *t1 = fmt->nb_chapters > 1 ? title_of(fmt->chapters[1]) : "";
            std::printf("  titles: %s / %s\n", t0, t1);
            CHECK(std::string(t0) == "Open" || std::string(t1) == "Open" || std::string(t0) == "Middle");
            avformat_close_input(&fmt);
        }
    }

    // ---- Export queue sequential execution, cancel, user presets.
    {
        Project p = tiny_project(media);
        ExportQueue q;
        ExportSettings a;
        a.path = dir + "/q1.mp4";
        a.speed = "ultrafast";
        a.audio = false;
        a.captions = CaptionExport::None;
        a.chapters = false;
        ExportSettings b = a;
        b.path = dir + "/q2.mp4";
        ExportSettings c = a;
        c.path = dir + "/q3.mp4";
        q.add(p, a, "one");
        const int id2 = q.add(p, b, "two");
        const int id3 = q.add(p, c, "three");
        CHECK(q.move(id3, -1));
        CHECK(q.remove(id2));
        CHECK(q.cancel(id3));  // still queued: drop it before the worker starts
        q.start();
        q.wait();
        auto snap = q.snapshot();
        int done = 0, cancelled = 0;
        for (const auto &j : snap) {
            std::printf("queue job %d %s status %d\n", j.id, j.name.c_str(), int(j.status));
            if (j.status == JobStatus::Done)
                ++done;
            if (j.status == JobStatus::Cancelled)
                ++cancelled;
        }
        CHECK(done >= 1);
        CHECK(g_file_test(a.path.c_str(), G_FILE_TEST_EXISTS));
        CHECK(cancelled >= 1 || !g_file_test(c.path.c_str(), G_FILE_TEST_EXISTS));

        UserExportPreset up;
        up.id = "mine";
        up.name = "My 720p";
        up.settings = a;
        up.settings.width = 1280;
        up.settings.height = 720;
        CHECK(save_user_preset(up));
        auto loaded = load_user_presets();
        CHECK(loaded.size() == 1 && loaded[0].name == "My 720p" && loaded[0].settings.width == 1280);
        CHECK(save_last_export(a, "youtube-1080p"));
        ExportSettings last;
        std::string pid;
        CHECK(load_last_export(last, &pid));
        CHECK(last.path == a.path && pid == "youtube-1080p");
        CHECK(delete_user_preset("mine"));
        CHECK(load_user_presets().empty());
    }

    // ---- Minimap pan / zoom mapping.
    {
        MinimapMap m;
        m.duration = 10 * S;
        m.width = 200;
        m.scroll = 2;
        m.pps = 40;
        m.canvas_w = 200;  // 5 seconds visible
        CHECK(std::fabs(m.x_of(0) - 0) < 0.01);
        CHECK(std::fabs(m.x_of(10 * S) - 200) < 0.01);
        CHECK(std::llabs(m.time_at(100) - 5 * S) < 20000);
        double vx = 0, vw = 0;
        m.viewport(vx, vw);
        std::printf("minimap viewport x=%.1f w=%.1f\n", vx, vw);
        CHECK(std::fabs(vx - 40) < 1.0);   // 2s / 10s * 200
        CHECK(std::fabs(vw - 100) < 1.0);  // 5s / 10s * 200
        const double scrolled = m.scroll_for_viewport_x(0);
        CHECK(scrolled < 0.01);
        double pps = 0, scroll = 0;
        m.zoom_viewport(0, 100, pps, scroll);
        CHECK(pps > 30 && pps < 50);  // 200 px / 5 s
        CHECK(scroll < 0.01);
    }

    // ---- Motion tracker on a synthetic moving square, bake keys, undo.
    {
        const std::string track_media = dir + "/track.mp4";
        testmedia::make_video(track_media, 160, 90, 12, 10, [](int n, int x, int y) {
            const int cx = 20 + n * 6, cy = 30 + n * 2;
            return (x >= cx && x < cx + 16 && y >= cy && y < cy + 16) ? 220 : 16;
        });
        TrackRequest req;
        req.path = track_media;
        req.clip_start = 0;
        req.clip_in = 0;
        req.clip_out = 12 * S / 10;
        req.box = {20, 30, 16, 16};
        req.project_w = 160;
        req.project_h = 90;
        req.source_w = 160;
        req.source_h = 90;
        req.fps = 10;
        TrackResult tr = track_region(req);
        CHECK(tr.ok && tr.samples.size() >= 8);
        const double dx = tr.samples.back().x - tr.samples.front().x;
        const double dy = tr.samples.back().y - tr.samples.front().y;
        std::printf("track dx=%.1f dy=%.1f samples=%zu\n", dx, dy, tr.samples.size());
        CHECK(dx > 30);  // square moved ~66 px
        CHECK(dy > 8);

        Editor ed;
        Project &p = ed.project;
        p.width = 160;
        p.height = 90;
        const int ot = p.add_track(TrackKind::Overlay, "Titles");
        Clip title;
        title.kind = ClipKind::Text;
        title.fit = false;
        title.text.text = "Follow";
        title.in = 0;
        title.out = S;
        title.start = 0;
        title.xf.x = 10;
        title.xf.y = 10;
        const int oid = p.add_clip(ot, title);
        CHECK(ed.edit("Track motion", [&](Project &pr) {
            bake_track_keys(*pr.clip(oid), tr.samples);
            pr.touch();
            return true;
        }));
        CHECK(ed.project.clip(oid)->has_keys("x") && ed.project.clip(oid)->has_keys("y"));
        CHECK(ed.project.clip(oid)->keys.at("x").back().v > 20);
        ed.undo();
        CHECK(!ed.project.clip(oid)->has_keys("x"));
        ed.redo();
        CHECK(ed.project.clip(oid)->has_keys("x"));
    }

    // ---- Rolling and crawling credits pixels.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int ot = p.add_track(TrackKind::Overlay, "Titles");
        Clip roll;
        roll.kind = ClipKind::Text;
        roll.fit = false;
        roll.text.text = "CREDITS";
        roll.text.size = 28;
        roll.text.align = 1;
        roll.text.box = false;
        roll.text.anim_in = TextAnim::Roll;
        roll.text.anim_out = TextAnim::None;
        roll.in = 0;
        roll.out = S;
        roll.start = 0;
        roll.xf.x = 40;
        roll.xf.y = 30;
        p.add_clip(ot, roll);
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_YUV420P;
        Compositor comp(p, o);
        FramePtr a = comp.render(S / 5);
        FramePtr b = comp.render(S / 2);
        FramePtr c = comp.render(4 * S / 5);
        const int ya = bright_centroid_y(a.get());
        const int yb = bright_centroid_y(b.get());
        const int yc = bright_centroid_y(c.get());
        std::printf("roll centroid y: start %d mid %d end %d\n", ya, yb, yc);
        CHECK(ya > yb && yb > yc);

        p.tracks.back().clips[0].text.anim_in = TextAnim::Crawl;
        p.touch();
        Compositor crawl(p, o);
        FramePtr d = crawl.render(S / 5);
        FramePtr e = crawl.render(S / 2);
        FramePtr f = crawl.render(4 * S / 5);
        const int xd = bright_centroid_x(d.get());
        const int xe = bright_centroid_x(e.get());
        const int xf = bright_centroid_x(f.get());
        std::printf("crawl centroid x: start %d mid %d end %d\n", xd, xe, xf);
        CHECK(xd > xe && xe > xf);
    }

    // ---- Smooth slow motion wiring: speed < 100% plus Blend uses framerate blend.
    {
        Clip c;
        c.kind = ClipKind::Media;
        c.speed = 0.5;
        c.in = 0;
        c.out = S;
        c.interp.motion = 1;
        const ConformPlan plan = conform_plan(c, 0, 30, 30);
        std::printf("slow blend filters: %s\n", plan.filters.c_str());
        CHECK(plan.filters.find("framerate") != std::string::npos);
        c.interp.motion = 2;
        const ConformPlan flow = conform_plan(c, 0, 30, 30);
        CHECK(flow.cache_filters.find("minterpolate") != std::string::npos);
        c.interp.motion = 0;
        const ConformPlan off = conform_plan(c, 0, 30, 30);
        CHECK(off.filters.find("framerate") == std::string::npos);

        Project p;
        Clip t;
        t.kind = ClipKind::Text;
        t.text.anim_in = TextAnim::Roll;
        t.text.text = "Credits";
        t.in = 0;
        t.out = S;
        t.fit = false;
        p.add_track(TrackKind::Overlay, "Titles");
        CHECK(p.add_clip(p.tracks[0].id, t) != 0);
        CHECK(project_format_needed(p) == 5);
        const std::string xml = project_to_xml(p, "/tmp");
        CHECK(xml.find("anim-in=\"3\"") != std::string::npos);
        Project q;
        std::string err;
        CHECK(project_from_xml(xml, "/tmp", q, &err));
        CHECK(!q.tracks.empty() && !q.tracks[0].clips.empty() && q.tracks[0].clips[0].text.anim_in == TextAnim::Roll);
        // Older files still open: format 4 sample if present is handled by compat tests.
        CHECK(project_format_needed(Project()) == 1);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
