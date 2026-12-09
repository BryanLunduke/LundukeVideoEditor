// SPDX-License-Identifier: GPL-3.0-or-later

#include "samples.hpp"

#include "av.hpp"
#include "media.hpp"
#include "writer.hpp"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <chrono>
#include <cmath>
#include <cstdio>

namespace lve {

namespace {

struct SourceGraph {
    AVFilterGraph *graph = nullptr;
    AVFilterContext *sink = nullptr;
    explicit SourceGraph(const std::string &desc, int frame_size = 0) {
        graph = avfilter_graph_alloc();
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(graph, desc.c_str(), &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        check(ret, "parse " + desc);
        check(avfilter_graph_config(graph, nullptr), "configure " + desc);
        sink = avfilter_graph_get_filter(graph, "buffersink@sink");
        if (!sink)
            sink = avfilter_graph_get_filter(graph, "abuffersink@sink");
        if (!sink)
            throw AvError("no sink in " + desc);
        if (frame_size)
            av_buffersink_set_frame_size(sink, unsigned(frame_size));
    }
    ~SourceGraph() { avfilter_graph_free(&graph); }
    // false at the end
    bool next(AVFrame *f) {
        int ret = av_buffersink_get_frame(sink, f);
        if (ret == AVERROR_EOF)
            return false;
        check(ret, "source frame");
        return true;
    }
};

void make_media(const std::string &path, const std::string &vdesc, const std::string &adesc) {
    WriterOptions wo;
    wo.video = !vdesc.empty();
    wo.crf = 21;
    wo.gop = 60;
    Writer w(path, wo);
    std::unique_ptr<SourceGraph> v, a;
    if (!vdesc.empty())
        v = std::make_unique<SourceGraph>(vdesc);
    a = std::make_unique<SourceGraph>(adesc, w.audio_frame_size());
    FramePtr vf = make_frame(), af = make_frame();
    bool vmore = bool(v), amore = true;
    std::int64_t vk = 0, as = 0;
    while (vmore || amore) {
        const bool do_video = vmore && (!amore || vk * 48000 / 30 <= as);
        if (do_video) {
            if (v->next(vf.get())) {
                vf->pts = vk++;
                w.video(vf.get());
                av_frame_unref(vf.get());
            } else {
                vmore = false;
            }
        } else {
            if (a->next(af.get())) {
                af->pts = as;
                as += af->nb_samples;
                w.audio(af.get());
                av_frame_unref(af.get());
            } else {
                amore = false;
            }
        }
    }
    w.finish();
}

void make_logo(const std::string &path) {
    const int s = 300;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, s, s);
    cairo_t *cr = cairo_create(surf);
    cairo_arc(cr, s / 2.0, s / 2.0, s / 2.0 - 6, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 0.07, 0.09, 0.12, 0.92);
    cairo_fill_preserve(cr);
    cairo_set_line_width(cr, 12);
    cairo_set_source_rgb(cr, 0.30, 0.69, 0.31);
    cairo_stroke(cr);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string("Sans Bold 82");
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, "LV", -1);
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    cairo_move_to(cr, (s - tw) / 2.0, (s - th) / 2.0 - 18);
    cairo_set_source_rgb(cr, 1, 1, 1);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_set_size(desc, 26 * PANGO_SCALE);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, "EDITOR", -1);
    pango_layout_get_pixel_size(layout, &tw, &th);
    cairo_move_to(cr, (s - tw) / 2.0, s * 0.68);
    cairo_set_source_rgb(cr, 0.30, 0.69, 0.31);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_write_to_png(surf, path.c_str());
    cairo_surface_destroy(surf);
}

}  // namespace

SampleFiles sample_files(const std::string &dir) {
    return {dir + "/sample-a.mp4", dir + "/sample-b.mp4", dir + "/music.m4a", dir + "/logo.png"};
}

// Camera-like grain, so the files decode like real footage instead of
// compressing to almost nothing. About 50 to 60 Mbit/s at 1080p30, close to a
// mirrorless camera's 50 Mbit/s H.264 mode: a heavy case, not a light one.
const char *const kGrain = "noise=alls=9:allf=t";

SampleFiles make_samples(const std::string &dir, double seconds, bool verbose) {
    const SampleFiles f = sample_files(dir);
    char d[32];
    std::snprintf(d, sizeof d, "%.3f", seconds);
    const std::string dur = d;
    // Timecode text: the source time, so a wrong seek shows on screen.
    const std::string tc = "drawtext=font=Sans:fontsize=64:fontcolor=white:box=1:boxcolor=black@0.55:boxborderw=14:"
                           "x=w-tw-60:y=60:text='%{pts\\:hms}'";
    if (verbose)
        std::printf("samples: %s\n", f.a.c_str());
    make_media(f.a,
               "gradients=s=1920x1080:r=30:d=" + dur +
                   ":c0=0x1b2838:c1=0x2f5f8f:c2=0x4caf50:c3=0x1b2838:nb_colors=4:speed=0.015,"
                   "drawgrid=w=160:h=160:t=1:c=white@0.08," +
                   "drawtext=font=Sans Bold:fontsize=120:fontcolor=white@0.9:x=120:y=(h-th)/2-40:text='SAMPLE A'," +
                   "drawtext=font=Sans:fontsize=44:fontcolor=white@0.8:x=124:y=(h/2)+70:text='Studio camera, generated'," +
                   tc + "," + kGrain + ",format=yuv420p,buffersink@sink",
               "sine=frequency=330:beep_factor=3:sample_rate=48000:duration=" + dur +
                   ",volume=0.5,aformat=sample_fmts=fltp:channel_layouts=stereo,abuffersink@sink");
    if (verbose)
        std::printf("samples: %s\n", f.b.c_str());
    make_media(f.b,
               "testsrc2=s=1920x1080:r=30:d=" + dur +
                   ",drawtext=font=Sans Bold:fontsize=120:fontcolor=white:box=1:boxcolor=black@0.5:boxborderw=20:"
                   "x=(w-tw)/2:y=h-th-120:text='SAMPLE B'," +
                   tc + "," + kGrain + ",format=yuv420p,buffersink@sink",
               "sine=frequency=550:sample_rate=48000:duration=" + dur +
                   ",volume=0.4,aformat=sample_fmts=fltp:channel_layouts=stereo,abuffersink@sink");
    if (verbose)
        std::printf("samples: %s\n", f.music.c_str());
    char md[32];
    std::snprintf(md, sizeof md, "%.3f", seconds * 1.5);
    make_media(f.music, "",
               std::string("aevalsrc=exprs='0.18*sin(2*PI*220*t)*(0.6+0.4*sin(2*PI*0.5*t))+0.12*sin(2*PI*277.2*t)+"
                           "0.10*sin(2*PI*329.6*t)':s=48000:d=") +
                   md + ",aformat=sample_fmts=fltp:channel_layouts=stereo,abuffersink@sink");
    make_logo(f.logo);
    return f;
}

double make_proxy(const std::string &src, const std::string &dst) {
    const auto t0 = std::chrono::steady_clock::now();
    VideoSource in(src);
    WriterOptions wo;
    wo.width = 960;
    wo.height = 540;
    wo.audio = false;
    wo.gop = 1;
    wo.crf = 23;
    wo.x264_preset = "ultrafast";
    Writer w(dst, wo);
    SwsContext *sws = sws_getContext(in.width(), in.height(), in.pix_fmt(), 960, 540, AV_PIX_FMT_YUV420P,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    FramePtr out = make_frame();
    out->width = 960;
    out->height = 540;
    out->format = AV_PIX_FMT_YUV420P;
    check(av_frame_get_buffer(out.get(), 0), "proxy frame");
    const Micros dur = in.duration();
    for (std::int64_t k = 0;; ++k) {
        const Micros t = k * kSecond / 30;
        if (t >= dur)
            break;
        const AVFrame *f = in.frame_at(t);
        if (!f)
            break;
        check(av_frame_make_writable(out.get()), "proxy writable");
        sws_scale(sws, f->data, f->linesize, 0, f->height, out->data, out->linesize);
        out->pts = k;
        w.video(out.get());
    }
    sws_freeContext(sws);
    w.finish();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

Project sample_project(const std::string &dir, double length) {
    const SampleFiles f = sample_files(dir);
    const double u = length / 30.0;  // the layout below is written for 30 s
    auto us = [u](double s) { return Micros(std::llround(s * u * kSecond)); };

    Project p;
    const int v1 = p.add_track(TrackKind::Video, "V1 Video 1");
    const int v2 = p.add_track(TrackKind::Video, "V2 Video 2");
    const int t1 = p.add_track(TrackKind::Overlay, "T1 Logo");
    const int t2 = p.add_track(TrackKind::Overlay, "T2 Titles");
    const int a1 = p.add_track(TrackKind::Audio, "A1 Audio 1");
    const int a2 = p.add_track(TrackKind::Audio, "A2 Music");

    auto media = [&](const std::string &path, const char *name, double in, double out, double start) {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = path;
        c.name = name;
        c.in = us(in);
        c.out = us(out);
        c.start = us(start);
        return c;
    };

    // V1 and A1: sample A then sample B, each linked to its own audio.
    const int va = p.add_clip(v1, media(f.a, "Sample A", 2, 17, 0));
    const int aa = p.add_clip(a1, media(f.a, "Sample A audio", 2, 17, 0));
    const int vb = p.add_clip(v1, media(f.b, "Sample B", 2, 17, 15));
    const int ab = p.add_clip(a1, media(f.b, "Sample B audio", 2, 17, 15));
    p.link(va, aa);
    p.link(vb, ab);

    // J-cut: B's sound starts 1.2 s before its picture. Unlink both pairs,
    // end A's audio early and start B's audio early, video untouched.
    p.unlink(aa);
    p.trim_out(aa, p.clip(aa)->out - us(1.2));
    p.unlink(ab);
    p.trim_in(ab, p.clip(ab)->in - us(1.2));

    // V2: picture-in-picture from B, bottom right, a third of the width.
    Clip pip = media(f.b, "Sample B (PiP)", 5, 17, 4);
    pip.fit = false;
    pip.xf.scale = 0.32;
    pip.xf.x = 1920 - 614 - 60;
    pip.xf.y = 1080 - 346 - 60;
    p.add_clip(v2, pip);

    // T1: the logo image over everything, slightly transparent.
    Clip logo;
    logo.kind = ClipKind::Image;
    logo.path = f.logo;
    logo.name = "Logo";
    logo.in = 0;
    logo.out = us(30);
    logo.start = 0;
    logo.fit = false;
    logo.xf.x = 60;
    logo.xf.y = 50;
    logo.xf.scale = 0.6;
    logo.xf.opacity = 0.9;
    p.add_clip(t1, logo);

    // T2: two lower-third titles.
    Clip title;
    title.kind = ClipKind::Text;
    title.name = "Title";
    title.in = 0;
    title.out = us(10);
    title.start = us(2);
    title.fit = false;
    title.xf.x = 80;
    title.xf.y = 800;
    title.text.text = "Lunduke Video Editor";
    title.text.subtitle = "Engine spike: one filter graph for preview and export";
    p.add_clip(t2, title);
    Clip title2 = title;
    title2.name = "Title 2";
    title2.out = us(8);
    title2.start = us(20);
    title2.text.text = "Picture-in-picture, logo and text";
    title2.text.subtitle = "Two audio tracks mixed with volume";
    p.add_clip(t2, title2);

    // A2: music under everything at 35 %.
    Clip music = media(f.music, "Music", 0, 30, 0);
    music.volume = 1.0;
    p.add_clip(a2, music);
    p.track(a2)->volume = 0.35;

    p.touch();
    return p;
}

}  // namespace lve
