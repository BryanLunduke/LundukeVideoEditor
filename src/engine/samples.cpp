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
    title.text.text = "Lunduke Video Editor\nOne filter graph for preview and export";
    p.add_clip(t2, title);
    Clip title2 = title;
    title2.name = "Title 2";
    title2.out = us(8);
    title2.start = us(20);
    title2.text.text = "Picture-in-picture, logo and text\nTwo audio tracks mixed with volume";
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

// ---------------------------------------------------------------- demo

#include "effects.hpp"
#include "project_io.hpp"

namespace lve {

namespace {

void make_card(const std::string &path, const char *title, const char *sub) {
    const int w = 1920, h = 1080;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(surf);
    cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, w, h);
    cairo_pattern_add_color_stop_rgb(g, 0, 0.07, 0.10, 0.16);
    cairo_pattern_add_color_stop_rgb(g, 1, 0.12, 0.22, 0.36);
    cairo_set_source(cr, g);
    cairo_paint(cr);
    cairo_pattern_destroy(g);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.05);
    for (int x = 0; x < w; x += 120) {
        cairo_rectangle(cr, x, 0, 1, h);
        cairo_fill(cr);
    }
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string("Sans Bold 150");
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, title, -1);
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    cairo_move_to(cr, (w - tw) / 2.0, h / 2.0 - th + 20);
    cairo_set_source_rgb(cr, 1, 1, 1);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_set_size(desc, 48 * PANGO_SCALE);
    pango_font_description_set_weight(desc, PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, sub, -1);
    pango_layout_get_pixel_size(layout, &tw, &th);
    cairo_move_to(cr, (w - tw) / 2.0, h / 2.0 + 60);
    cairo_set_source_rgb(cr, 0.30, 0.69, 0.31);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_write_to_png(surf, path.c_str());
    cairo_surface_destroy(surf);
}

}  // namespace

std::string make_demo(const std::string &dir, bool verbose) {
    const std::string a = dir + "/Studio A-roll.mp4";
    const std::string screen = dir + "/Screen Capture.mp4";
    const std::string fractal = dir + "/Fractal B-roll.mp4";
    const std::string life = dir + "/Game of Life.mp4";
    const std::string music = dir + "/Neon Drive (music).m4a";
    const std::string logo = dir + "/Logo Bug.png";
    const std::string card = dir + "/Title Card.png";
    auto say = [&](const std::string &p) {
        if (verbose)
            std::printf("demo: %s\n", p.c_str());
    };
    // Speech-like sound: a voice band tone with a syllable envelope.
    const std::string voice =
        "aevalsrc=exprs='0.35*sin(2*PI*180*t+2*sin(2*PI*3*t))*pow(abs(sin(2*PI*2.7*t)*sin(2*PI*0.9*t+1)),0.7)':"
        "s=48000:d=%D,highpass=f=90,lowpass=f=3400,aformat=sample_fmts=fltp:channel_layouts=stereo,abuffersink@sink";
    auto sub = [](std::string s, const char *d) {
        const auto i = s.find("%D");
        return s.replace(i, 2, d);
    };
    say(a);
    make_media(a,
               "gradients=s=1920x1080:r=30:d=24:c0=0x3a2a1e:c1=0x6b4a2f:c2=0x2c3e50:c3=0x3a2a1e:nb_colors=4:speed=0.01,"
               "drawbox=x=1080:y=300:w=640:h=400:c=0x10151c@1:t=fill,"
               "drawbox=x=1100:y=320:w=600:h=360:c=0x2f6fb0@1:t=fill,"
               "drawbox=x=1130:y=360:w=420:h=18:c=white@0.85:t=fill,"
               "drawbox=x=1130:y=410:w=300:h=18:c=white@0.6:t=fill,"
               "drawbox=x=1130:y=460:w=360:h=18:c=white@0.6:t=fill,"
               "drawbox=x=1300:y=700:w=200:h=40:c=0x1d1d1d@1:t=fill,"
               "drawbox=x=0:y=760:w=1920:h=320:c=0x4a3020@1:t=fill,"
               "drawbox=x=200:y=420:w=60:h=260:c=0xc0392b@1:t=fill,drawbox=x=270:y=460:w=50:h=220:c=0xf1c40f@1:t=fill,"
               "drawbox=x=330:y=440:w=55:h=240:c=0x27ae60@1:t=fill,drawbox=x=395:y=480:w=45:h=200:c=0x2980b9@1:t=fill,"
               "drawbox=x=150:y=680:w=600:h=20:c=0x6d4c33@1:t=fill,"
               "noise=alls=5:allf=t,format=yuv420p,buffersink@sink",
               sub(voice, "24"));
    say(screen);
    make_media(screen,
               "color=c=0x1e2229:s=1920x1080:r=30:d=14,"
               "drawbox=x=0:y=0:w=1920:h=44:c=0x2d323b@1:t=fill,"
               "drawbox=x=120:y=120:w=1000:h=700:c=0x0c0f13@1:t=fill,"
               "drawbox=x=120:y=120:w=1000:h=36:c=0x3b4250@1:t=fill,"
               "drawtext=font=Monospace:fontsize=30:fontcolor=0x4caf50:x=150:y=180+mod(t*60\\,560):text='$ sudo apt install lunduke-video-editor',"
               "drawtext=font=Monospace:fontsize=30:fontcolor=white@0.8:x=150:y=230+mod(t*60\\,560):text='Reading package lists... Done',"
               "drawbox=x=1200:y=200:w=600:h=420:c=0xeceff1@1:t=fill,"
               "drawbox=x=1200:y=200:w=600:h=36:c=0x4caf50@1:t=fill,"
               "drawtext=font=Sans Bold:fontsize=34:fontcolor=0x263238:x=1230:y=270:text='Command Center',"
               "drawtext=font=Sans:fontsize=26:fontcolor=0x455a64:x=1230:y=330:text='Updates  -  Up to date',"
               "format=yuv420p,buffersink@sink",
               sub(voice, "14"));
    say(fractal);
    make_media(fractal,
               "sierpinski=s=1920x1080:r=30:type=triangle:jump=1,trim=duration=10,"
               "lutrgb=r=val*0.3:g=val*0.75:b=val*0.4,format=yuv420p,buffersink@sink",
               "anoisesrc=d=10:c=pink:r=48000:a=0.05,aformat=sample_fmts=fltp:channel_layouts=stereo,abuffersink@sink");
    say(life);
    make_media(life,
               "life=s=480x270:r=30:mold=10:ratio=0.12:death_color=#101820:life_color=#4caf50:mold_color=#1b3a5f,"
               "trim=duration=10,scale=1920:1080:flags=neighbor,format=yuv420p,buffersink@sink",
               "anoisesrc=d=10:c=brown:r=48000:a=0.04,aformat=sample_fmts=fltp:channel_layouts=stereo,abuffersink@sink");
    say(music);
    make_media(music, "",
               "aevalsrc=exprs='(0.16*sin(2*PI*110*t)+0.10*sin(2*PI*164.8*t)+0.08*sin(2*PI*220*t*(1+0.25*gte(mod(t,4),2))))"
               "*(0.55+0.45*sin(2*PI*2*t)^2)':s=48000:d=60,aformat=sample_fmts=fltp:channel_layouts=stereo,"
               "abuffersink@sink");
    say(logo);
    make_logo(logo);
    say(card);
    make_card(card, "DESK TOUR", "A Lunduke Video Editor demo");

    Project p;
    const int v1 = p.add_track(TrackKind::Video, "Video 1");
    const int v2 = p.add_track(TrackKind::Video, "Video 2");
    const int t1 = p.add_track(TrackKind::Overlay, "Titles");
    const int a1 = p.add_track(TrackKind::Audio, "Audio 1");
    const int a2 = p.add_track(TrackKind::Audio, "Music");
    for (const auto &path : {a, screen, fractal, life, music, logo, card}) {
        MediaItem m;
        std::string err;
        if (probe_media(path, m, &err))
            p.add_media(m);
    }
    auto len = [&](const std::string &path) {
        const MediaItem *m = p.media_item(path);
        return m ? m->duration : 10 * kSecond;
    };
    auto media = [&](const std::string &path, const char *name, double in, double out, double start) {
        Clip c;
        c.kind = ClipKind::Media;
        c.path = path;
        c.name = name;
        c.in = Micros(in * kSecond);
        c.out = Micros(out * kSecond);
        c.start = Micros(start * kSecond);
        c.source_length = len(path);
        return c;
    };
    Clip cardc;
    cardc.kind = ClipKind::Image;
    cardc.path = card;
    cardc.name = "Title Card.png";
    cardc.out = 4 * kSecond;
    p.add_clip(v1, cardc);
    const int va = p.add_clip(v1, media(a, "Studio A-roll.mp4", 2, 20, 4));
    const int aa = p.add_clip(a1, media(a, "Studio A-roll.mp4", 2, 20, 4));
    p.link(va, aa);
    const int vs = p.add_clip(v1, media(screen, "Screen Capture.mp4", 1, 12, 22));
    const int as = p.add_clip(a1, media(screen, "Screen Capture.mp4", 1, 12, 22));
    p.link(vs, as);
    p.set_transition(vs, kSecond);
    // J-cut: the screen capture's sound starts 1.2 s early.
    p.unlink(as);
    p.trim_out(aa, p.clip(aa)->out - Micros(1.2 * kSecond), false);
    p.trim_in(as, p.clip(as)->in - Micros(1.2 * kSecond), false);
    p.add_clip(v1, media(fractal, "Fractal B-roll.mp4", 0, 8, 33));
    p.add_clip(v1, media(life, "Game of Life.mp4", 0, 7, 41));

    Clip pip = media(life, "Game of Life.mp4", 2, 9, 12);
    pip.fit = false;
    pip.xf.scale = 0.3;
    pip.xf.x = 1920 - 576 - 70;
    pip.xf.y = 70;
    pip.effects.push_back(make_effect("fade"));
    p.add_clip(v2, pip);
    Clip bug;
    bug.kind = ClipKind::Image;
    bug.path = logo;
    bug.name = "Logo Bug.png";
    bug.fit = false;
    bug.out = 40 * kSecond;
    bug.start = 4 * kSecond;
    bug.xf.x = 1650;
    bug.xf.y = 60;
    bug.xf.scale = 0.6;
    bug.xf.opacity = 0.9;
    // Logo sits on the titles track's neighbour so V2 PiP and logo both show.
    const int t2 = p.add_track(TrackKind::Overlay, "Logo");
    p.add_clip(t2, bug);

    Clip title;
    title.kind = ClipKind::Text;
    title.name = "LCOS 1.1 Beta 1";
    title.fit = false;
    title.out = 7 * kSecond;
    title.start = 6 * kSecond;
    title.xf.x = 90;
    title.xf.y = 820;
    title.text.text = "LCOS 1.1 Beta 1\nNow with a better Command Center";
    title.text.anim_in = TextAnim::SlideUp;
    p.add_clip(t1, title);
    Clip t2c = title;
    t2c.name = "Thanks for watching";
    t2c.start = 42 * kSecond;
    t2c.out = 5 * kSecond;
    t2c.xf.x = 600;
    t2c.xf.y = 460;
    t2c.text.text = "Thanks for watching\nlunduke.com";
    t2c.text.align = 1;
    t2c.text.size = 56;
    t2c.text.accent = 0;
    p.add_clip(t1, t2c);
    Clip intro = title;
    intro.name = "Desk Tour Pt 1";
    intro.start = 0;
    intro.out = 3 * kSecond;
    intro.xf.x = 90;
    intro.xf.y = 90;
    intro.text.text = "Desk Tour Pt 1";
    intro.text.size = 36;
    p.add_clip(t1, intro);

    Clip m = media(music, "Neon Drive (music).m4a", 0, 48, 0);
    m.effects.push_back(make_effect("afade"));
    p.add_clip(a2, m);
    p.track(a2)->volume = 0.35;

    // Effects on the A-roll, like the mockups.
    Clip *ca = p.clip(va);
    Effect bc = make_effect("brightness");
    bc.params["brightness"] = 8;
    bc.params["contrast"] = 1.12;
    ca->effects.push_back(bc);
    Effect vg = make_effect("vignette");
    ca->effects.push_back(vg);
    Clip *caa = p.clip(aa);
    Effect eq = make_effect("eq");
    eq.params["bass"] = -3;
    eq.params["treble"] = 2;
    caa->effects.push_back(eq);
    caa->effects.push_back(make_effect("denoise"));

    p.add_marker(12 * kSecond, "B-roll here");
    p.add_marker(Micros(36 * kSecond), "Outro");
    // Track order bottom to top: V1, V2, Logo, Titles.
    std::vector<Track> order;
    for (int id : {v1, v2, t2, t1, a1, a2})
        order.push_back(*p.track(id));
    p.tracks = order;
    p.touch();
    const std::string path = dir + "/Desk Tour Pt 1.lve";
    std::string err;
    if (!save_project(p, path, &err))
        throw AvError("save demo: " + err);
    say(path);
    return path;
}

}  // namespace lve
