// SPDX-License-Identifier: GPL-3.0-or-later
// Round 3 audit regressions: mixed-grade preview geometry, stored-sequence
// media, ProRes profile, shuttle cache, flow readiness, nest length, export
// progress, save/load, volume fold, and MP4 chapters.

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/grade.hpp"
#include "../src/engine/media.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/shuttle_audio.hpp"
#include "../src/engine/stabilize.hpp"
#include "../src/engine/writer.hpp"
#include "check.hpp"
#include "media_util.hpp"

#include <glib.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}

using namespace lve;

namespace {

constexpr Micros S = kSecond;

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
    if (f->format == AV_PIX_FMT_RGBA) {
        const std::uint8_t *p = f->data[0] + y * f->linesize[0] + x * 4;
        return int(std::lround(0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]));
    }
    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P)
        return f->data[0][y * f->linesize[0] + x];
    return 0;
}

double mean_g(const AVFrame *f) {
    if (!f || f->format != AV_PIX_FMT_RGBA)
        return 0;
    double s = 0;
    int n = 0;
    for (int y = 0; y < f->height; y += 2)
        for (int x = 0; x < f->width; x += 2) {
            s += f->data[0][y * f->linesize[0] + x * 4 + 1];
            ++n;
        }
    return n ? s / n : 0;
}

std::vector<std::pair<std::string, double>> chapter_marks(const std::string &path) {
    std::vector<std::pair<std::string, double>> out;
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return out;
    avformat_find_stream_info(fmt, nullptr);
    for (unsigned i = 0; i < fmt->nb_chapters; ++i) {
        AVChapter *ch = fmt->chapters[i];
        AVDictionaryEntry *e = av_dict_get(ch->metadata, "title", nullptr, 0);
        out.push_back({e && e->value ? e->value : "", ch->start * av_q2d(ch->time_base)});
    }
    avformat_close_input(&fmt);
    return out;
}

double chapter_named(const std::vector<std::pair<std::string, double>> &chs, const std::string &name) {
    for (const auto &c : chs)
        if (c.first == name)
            return c.second;
    return -1;
}

int video_profile(const std::string &path) {
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return -1;
    avformat_find_stream_info(fmt, nullptr);
    int profile = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            profile = fmt->streams[i]->codecpar->profile;
    avformat_close_input(&fmt);
    return profile;
}

}  // namespace

int main() {
    const std::string dir = testmedia::temp_dir("lve-round3-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", (dir + "/xdg").c_str(), TRUE);

    const std::string red = dir + "/red.mp4";
    const std::string blue = dir + "/blue.mp4";
    testmedia::make_video(red, 160, 90, 30, 10, [](int, int, int) { return 80; }, 0, true);
    testmedia::make_video(blue, 80, 46, 30, 10, [](int, int, int) { return 180; });

    // ---- Bug 1 + 9: mixed-grade GPU preview keeps placement and adjustment.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        p.fps_den = 1;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        const int v2 = p.add_track(TrackKind::Video, "V2");
        p.add_clip(v1, media_clip(red, 0, 2 * S, 0, 3 * S));
        Clip over = media_clip(blue, 0, 2 * S, 0, 3 * S);
        over.fit = false;
        over.xf.scale = 0.4;
        over.xf.x = 90;
        over.xf.y = 8;
        const int oid = p.add_clip(v2, over);
        p.clip(v1 ? p.tracks[0].clips[0].id : 0);
        p.tracks[0].clips[0].grade.contrast = 1.2;
        p.clip(oid)->grade.saturation = 0.3;
        p.touch();

        CompositorOptions cpu;
        cpu.out_format = AV_PIX_FMT_RGBA;
        cpu.scale = 1.0;
        Compositor cc(p, cpu);
        FramePtr cf = cc.render(S / 2);
        CHECK(cf);
        const int cpu_corner = luma_at(cf.get(), 150, 20);
        const int cpu_far = luma_at(cf.get(), 10, 10);

        CompositorOptions gpu = cpu;
        gpu.preview = true;
        gpu.gpu_grade = true;
        Compositor gc(p, gpu);
        FramePtr gf = gc.render(S / 2);
        CHECK(gf);
        CHECK(gc.mixed_gpu_grade());
        const int gpu_corner = luma_at(gf.get(), 150, 20);
        const int gpu_far = luma_at(gf.get(), 10, 10);
        std::printf("overlay CPU corner/far %d/%d GPU %d/%d\n", cpu_corner, cpu_far, gpu_corner, gpu_far);
        CHECK(std::abs(cpu_corner - gpu_corner) < 18);
        CHECK(std::abs(cpu_far - gpu_far) < 18);
        CHECK(std::abs(gpu_corner - gpu_far) > 20);

        // Wipe and slide keep left/right geometry.
        Project w;
        w.width = 160;
        w.height = 90;
        w.fps_num = 10;
        const int wv = w.add_track(TrackKind::Video, "V1");
        w.add_clip(wv, media_clip(red, 0, S, 0, 3 * S));
        Clip in = media_clip(blue, 0, S, S, 3 * S);
        in.transition = S / 2;
        in.transition_type = TransitionType::Wipe;
        w.add_clip(wv, in);
        w.tracks[0].clips[0].grade.contrast = 1.3;
        w.tracks[0].clips[1].grade.saturation = 0.2;
        w.touch();
        Compositor cw(w, cpu), gw(w, gpu);
        FramePtr cwf = cw.render(S + S / 4);
        FramePtr gwf = gw.render(S + S / 4);
        const int cpu_l = luma_at(cwf.get(), 20, 45), cpu_r = luma_at(cwf.get(), 140, 45);
        const int gpu_l = luma_at(gwf.get(), 20, 45), gpu_r = luma_at(gwf.get(), 140, 45);
        std::printf("wipe CPU L/R %d/%d GPU %d/%d\n", cpu_l, cpu_r, gpu_l, gpu_r);
        CHECK(std::abs(cpu_l - gpu_l) < 20);
        CHECK(std::abs(cpu_r - gpu_r) < 20);
        CHECK(std::abs(gpu_l - gpu_r) > 20);

        w.tracks[0].clips[1].transition_type = TransitionType::Slide;
        w.touch();
        Compositor cs(w, cpu), gs(w, gpu);
        FramePtr csf = cs.render(S + S / 4);
        FramePtr gsf = gs.render(S + S / 4);
        std::printf("slide CPU L/R %d/%d GPU %d/%d\n", luma_at(csf.get(), 20, 45), luma_at(csf.get(), 140, 45),
                    luma_at(gsf.get(), 20, 45), luma_at(gsf.get(), 140, 45));
        CHECK(std::abs(luma_at(csf.get(), 20, 45) - luma_at(gsf.get(), 20, 45)) < 20);
        CHECK(std::abs(luma_at(csf.get(), 140, 45) - luma_at(gsf.get(), 140, 45)) < 20);

        // Adjustment layer on a mixed-grade crossfade.
        Project a = w;
        a.tracks[0].clips[1].transition_type = TransitionType::Crossfade;
        const int ov = a.add_track(TrackKind::Overlay, "Adj");
        Clip adj;
        adj.kind = ClipKind::Adjust;
        adj.start = 0;
        adj.out = 3 * S;
        adj.grade.contrast = 1.6;
        a.add_clip(ov, adj);
        a.touch();
        Compositor ca(a, cpu), ga(a, gpu);
        FramePtr caf = ca.render(S + S / 4);
        FramePtr gaf = ga.render(S + S / 4);
        std::printf("adjust mean G CPU %.1f GPU %.1f\n", mean_g(caf.get()), mean_g(gaf.get()));
        CHECK(std::abs(mean_g(caf.get()) - mean_g(gaf.get())) < 8);
    }

    // ---- Bug 4: relink and media_used walk stored sequences.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        p.add_clip(v1, media_clip(red, 0, S, 0, 3 * S));
        MediaItem mb;
        mb.path = blue;
        mb.name = "blue.mp4";
        mb.duration = 3 * S;
        p.add_media(mb);
        const int s2 = p.new_sequence("Two");
        CHECK(p.open_sequence(s2));
        p.add_clip(p.tracks.front().id, media_clip(blue, 0, S, 0, 3 * S));
        CHECK(p.open_sequence(1));
        CHECK(p.media_used(blue));
        CHECK(!p.remove_media(blue));
        MediaItem moved = mb;
        moved.path = dir + "/blue-moved.mp4";
        CHECK(g_rename(blue.c_str(), moved.path.c_str()) == 0 || true);
        // Relink updates the stored sequence even while sequence 1 is open.
        const int n = p.relink(blue, moved);
        std::printf("relink stored clips %d used=%d\n", n, int(p.media_used(moved.path)));
        CHECK(n >= 1);
        CHECK(p.open_sequence(s2));
        CHECK(p.tracks.front().clips.front().path == moved.path);
        CHECK(p.open_sequence(1));
        // Restore the original name for later tests that still open `blue`.
        MediaItem back = moved;
        back.path = blue;
        g_rename(moved.path.c_str(), blue.c_str());
        p.relink(moved.path, back);
    }

    // ---- Bug 5: ProRes segment re-encode keeps the Standard profile.
    if (Writer::encoder_available("prores_ks")) {
        const std::string pr = dir + "/std.mov";
        {
            WriterOptions wo;
            wo.width = 160;
            wo.height = 90;
            wo.fps = AVRational{10, 1};
            wo.video_codec = "prores_ks";
            wo.profile = "standard";
            wo.pix_fmt = AV_PIX_FMT_YUV422P10LE;
            wo.audio = false;
            Writer wr(pr, wo);
            for (int n = 0; n < 30; ++n) {
                FramePtr f = make_frame();
                f->width = 160;
                f->height = 90;
                f->format = AV_PIX_FMT_YUV422P10LE;
                av_frame_get_buffer(f.get(), 0);
                for (int y = 0; y < 90; ++y)
                    for (int x = 0; x < 160; ++x)
                        reinterpret_cast<std::uint16_t *>(f->data[0] + y * f->linesize[0])[x] = 400;
                for (int p = 1; p < 3; ++p)
                    for (int y = 0; y < 90; ++y)
                        for (int x = 0; x < 80; ++x)
                            reinterpret_cast<std::uint16_t *>(f->data[p] + y * f->linesize[p])[x] = 512;
                f->pts = n;
                wr.video(f.get());
            }
            wr.finish();
        }
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(pr, 0, 3 * S, 0, 3 * S));
        Clip title;
        title.kind = ClipKind::Text;
        title.start = S;
        title.out = S;
        title.text.text = "Title";
        const int ov = p.add_track(TrackKind::Overlay, "T");
        p.add_clip(ov, title);
        ExportSettings es = preset_settings("prores-422");
        es.path = dir + "/seg.mov";
        es.audio = false;
        es.captions = CaptionExport::None;
        ExportResult er = export_project(p, es);
        std::printf("prores segment ok=%d codec=%s profile=%d\n", int(er.ok), er.video_codec.c_str(),
                    video_profile(es.path));
        CHECK(er.ok);
        CHECK(video_profile(pr) == AV_PROFILE_PRORES_STANDARD);
        CHECK(video_profile(es.path) == AV_PROFILE_PRORES_STANDARD);
    }

    // ---- Bug 6: shuttle window is dropped after a mix change.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        const int at = p.add_track(TrackKind::Audio, "A1");
        p.add_clip(vt, media_clip(red, 0, 3 * S, 0, 3 * S));
        Clip ac = media_clip(red, 0, 3 * S, 0, 3 * S);
        p.add_clip(at, ac);
        AudioMixer mix(p, AV_SAMPLE_FMT_FLT, 1024);
        const std::int64_t len = 3 * AudioMixer::kRate;
        ShuttleAudio sh(mix, len);
        sh.start(0, 2.0);
        std::vector<float> buf(2048);
        sh.render(buf.data(), 1024);
        float peak1 = 0;
        for (float v : buf)
            peak1 = std::max(peak1, std::fabs(v));
        p.tracks.back().muted = true;
        p.touch();
        mix.project_changed();
        sh.invalidate();
        sh.start(1000, 2.0);
        sh.render(buf.data(), 1024);
        float peak2 = 0;
        for (float v : buf)
            peak2 = std::max(peak2, std::fabs(v));
        AudioMixer mix2(p, AV_SAMPLE_FMT_FLT, 1024);
        mix2.seek(1000 * kSecond / AudioMixer::kRate);
        FramePtr mf = mix2.next();
        float mpeak = 0;
        if (mf)
            for (int i = 0; i < mf->nb_samples * 2; ++i)
                mpeak = std::max(mpeak, std::fabs(reinterpret_cast<float *>(mf->data[0])[i]));
        std::printf("shuttle peak before %.3f after mute %.3f mixer %.3f\n", peak1, peak2, mpeak);
        CHECK(peak1 > 0.05f);
        CHECK(peak2 < 0.02f);
        CHECK(mpeak < 0.02f);
    }

    // ---- Bug 7: flow_ready follows project FPS.
    {
        const std::string flow = dir + "/flow25.mp4";
        testmedia::make_video(flow, 64, 36, 25, 25, [](int n, int x, int) { return 40 + n + (x & 7); });
        Clip c = media_clip(flow, 0, S, 0, S);
        c.interp.motion = 2;
        flow_request(c, 30);
        // Readiness at 24 fps must not reuse a 30 fps key.
        const bool ready24 = flow_ready(c, 24);
        const bool ready30 = flow_ready(c, 30);
        std::printf("flow ready 30=%d 24=%d\n", int(ready30), int(ready24));
        CHECK(!ready24);
        CHECK(clip_heavy_cache(c, 24) != HeavyCache::Ready);
    }

    // ---- Bug 8: untrimmed nest follows inner duration; a trim stays put.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        p.add_clip(v1, media_clip(red, 0, S, 0, 3 * S));
        const int inner = p.new_sequence("Inner");
        CHECK(p.open_sequence(inner));
        p.add_clip(p.tracks.front().id, media_clip(red, 0, S, 0, 3 * S));
        CHECK(p.open_sequence(1));
        const int nid = p.nest_sequence(inner, v1, 0, 2 * S);
        CHECK(nid);
        CHECK(p.clip(nid)->duration() == S);
        CHECK(p.open_sequence(inner));
        p.clip(p.tracks.front().clips.front().id)->out = 2 * S;
        p.touch();
        CHECK(p.open_sequence(1));
        p.touch();
        std::printf("nest after inner extend %lld\n", (long long)p.clip(nid)->duration());
        CHECK(p.clip(nid)->duration() == 2 * S);

        CHECK(p.trim_out(nid, S + S / 2));
        CHECK(p.open_sequence(inner));
        p.clip(p.tracks.front().clips.front().id)->out = 3 * S;
        p.touch();
        CHECK(p.open_sequence(1));
        p.touch();
        std::printf("trimmed nest stays %lld\n", (long long)p.clip(nid)->duration());
        CHECK(p.clip(nid)->duration() == S + S / 2);
    }

    // ---- Bug 10: smart-copy export reports progress through 1.0.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(red, 0, 2 * S, 0, 3 * S));
        ExportSettings es;
        es.path = dir + "/copy.mp4";
        es.audio = false;
        es.captions = CaptionExport::None;
        es.chapters = false;
        int calls = 0;
        double last = -1;
        es.progress = [&](double f) {
            ++calls;
            last = f;
            return true;
        };
        ExportResult er = export_project(p, es);
        std::printf("smart copy ok=%d smart=%d calls=%d last=%.2f\n", int(er.ok), int(er.smart_copy), calls, last);
        CHECK(er.ok);
        CHECK(calls >= 1);
        CHECK(last >= 0.999);
    }

    // ---- Bug 11: save refuses a project load would reject.
    {
        Project p;
        p.width = 64;
        p.height = 36;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        p.add_clip(v1, media_clip(red, 0, S, 0, 3 * S));
        const int s2 = p.new_sequence("Two");
        CHECK(p.open_sequence(s2));
        Track &tr = p.tracks.front();
        Clip a = media_clip(red, 0, S, 0, 3 * S);
        a.id = p.next_id();
        p.set_next_id(p.next_id() + 1);
        Clip b = media_clip(red, 0, S, S / 2, 3 * S);
        b.id = p.next_id();
        p.set_next_id(p.next_id() + 1);
        tr.clips.push_back(a);
        tr.clips.push_back(b);
        CHECK(p.open_sequence(1));
        const std::string lve = dir + "/overlap.lve";
        std::string err;
        CHECK(!save_project(p, lve, &err));
        CHECK(err.find("overlap") != std::string::npos || err.find("cannot save") != std::string::npos);
        CHECK(!g_file_test(lve.c_str(), G_FILE_TEST_EXISTS));
    }

    // ---- Bug 12: legacy volume effects fold in stored sequences too.
    {
        Project p;
        p.width = 64;
        p.height = 36;
        const int v1 = p.add_track(TrackKind::Video, "V1");
        p.add_clip(v1, media_clip(red, 0, S, 0, 3 * S));
        const int s2 = p.new_sequence("Two");
        CHECK(p.open_sequence(s2));
        const int cid = p.add_clip(p.tracks.front().id, media_clip(red, 0, S, 0, 3 * S));
        Effect vol;
        vol.type = "volume";
        vol.enabled = true;
        vol.params["gain"] = 6.0;
        p.clip(cid)->effects.push_back(vol);
        p.clip(cid)->volume = 1.0;
        CHECK(p.open_sequence(1));
        const std::string lve = dir + "/vol.lve";
        std::string err;
        CHECK(save_project(p, lve, &err));
        Project loaded;
        CHECK(load_project(lve, loaded, &err));
        CHECK(loaded.open_sequence(s2));
        const Clip *c = loaded.clip(cid);
        CHECK(c);
        bool has_vol = false;
        if (c)
            for (const auto &e : c->effects)
                if (e.type == "volume")
                    has_vol = true;
        std::printf("stored volume %.3f effect=%d\n", c ? c->volume : 0, int(has_vol));
        CHECK(c && !has_vol);
        CHECK(c && c->volume > 1.5);
    }

    // ---- Bug 14: MP4 chapter times match MKV for an In/Out range.
    {
        Project p;
        p.width = 160;
        p.height = 90;
        p.fps_num = 10;
        const int vt = p.add_track(TrackKind::Video, "V1");
        p.add_clip(vt, media_clip(red, 0, 3 * S, 0, 3 * S));
        p.add_marker(S + S / 2, "A");
        p.add_marker(2 * S + S / 2, "B");
        auto export_chap = [&](const std::string &path) {
            ExportSettings es;
            es.path = path;
            es.audio = false;
            es.captions = CaptionExport::None;
            es.chapters = true;
            es.start = S / 2;
            es.end = 3 * S;
            es.speed = "ultrafast";
            CHECK(export_project(p, es).ok);
            return chapter_marks(path);
        };
        const auto mkv = export_chap(dir + "/ch.mkv");
        const auto mp4 = export_chap(dir + "/ch.mp4");
        g_setenv("LVE_NO_SMART_COPY", "1", TRUE);
        const auto mp4_full = export_chap(dir + "/ch-full.mp4");
        g_unsetenv("LVE_NO_SMART_COPY");
        std::printf("mkv A/B %.3f/%.3f mp4 %.3f/%.3f full %.3f/%.3f\n", chapter_named(mkv, "A"), chapter_named(mkv, "B"),
                    chapter_named(mp4, "A"), chapter_named(mp4, "B"), chapter_named(mp4_full, "A"),
                    chapter_named(mp4_full, "B"));
        CHECK(std::fabs(chapter_named(mkv, "A") - 1.0) < 0.05);
        CHECK(std::fabs(chapter_named(mp4, "A") - chapter_named(mkv, "A")) < 0.05);
        CHECK(std::fabs(chapter_named(mp4, "B") - chapter_named(mkv, "B")) < 0.05);
        CHECK(std::fabs(chapter_named(mp4_full, "A") - chapter_named(mkv, "A")) < 0.05);
        CHECK(std::fabs(chapter_named(mp4_full, "B") - chapter_named(mkv, "B")) < 0.05);
    }

    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
