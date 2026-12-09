// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Small helpers for the film-round tests: synthetic files with exact pixel
// values and colour tags, reading pixels back, and temp-dir cleanup.

#include "../src/engine/compositor.hpp"
#include "../src/engine/writer.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <cstdint>
#include <functional>
#include <string>

namespace tu {

inline std::string make_tmp(const char *tmpl) {
    gchar *d = g_dir_make_tmp(tmpl, nullptr);
    std::string s = d;
    g_free(d);
    return s;
}

inline void rm_tree(const std::string &path) {
    if (g_file_test(path.c_str(), G_FILE_TEST_IS_DIR) && !g_file_test(path.c_str(), G_FILE_TEST_IS_SYMLINK)) {
        if (GDir *d = g_dir_open(path.c_str(), 0, nullptr)) {
            while (const char *n = g_dir_read_name(d))
                rm_tree(path + "/" + n);
            g_dir_close(d);
        }
        g_rmdir(path.c_str());
    } else {
        g_unlink(path.c_str());
    }
}

// Write `frames` frames of a w x h video. fill(frame, index) sets the pixels
// (the frame is allocated in `fmt`). Encoded losslessly by default.
inline void write_video(const std::string &path, int w, int h, AVPixelFormat fmt, lve::ColourTags tags, int frames,
                        const std::function<void(AVFrame *, int)> &fill, const std::string &codec = "ffv1",
                        AVRational fps = {30, 1}) {
    lve::WriterOptions o;
    o.width = w;
    o.height = h;
    o.fps = fps;
    o.audio = false;
    o.video_codec = codec;
    o.pix_fmt = fmt;
    o.colour = tags;
    o.gop = 1;
    o.crf = 0;
    lve::Writer wr(path, o);
    for (int i = 0; i < frames; ++i) {
        lve::FramePtr f = lve::make_frame();
        f->width = w;
        f->height = h;
        f->format = fmt;
        av_frame_get_buffer(f.get(), 0);
        fill(f.get(), i);
        f->pts = i;
        wr.video(f.get());
    }
    wr.finish();
}

// Set every pixel of plane p (8 or 16 bit) to v.
inline void fill_plane(AVFrame *f, int p, unsigned v) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(AVPixelFormat(f->format));
    const int w = (p == 1 || p == 2) ? AV_CEIL_RSHIFT(f->width, d->log2_chroma_w) : f->width;
    const int h = (p == 1 || p == 2) ? AV_CEIL_RSHIFT(f->height, d->log2_chroma_h) : f->height;
    for (int y = 0; y < h; ++y) {
        std::uint8_t *row = f->data[p] + std::ptrdiff_t(y) * f->linesize[p];
        for (int x = 0; x < w; ++x) {
            if (d->comp[0].depth > 8)
                reinterpret_cast<std::uint16_t *>(row)[x] = std::uint16_t(v);
            else
                row[x] = std::uint8_t(v);
        }
    }
}

// RGBA (or any packed 4-byte) pixel at x, y.
inline void rgba_at(const AVFrame *f, int x, int y, int &r, int &g, int &b) {
    const std::uint8_t *p = f->data[0] + std::ptrdiff_t(y) * f->linesize[0] + 4 * x;
    r = p[0];
    g = p[1];
    b = p[2];
}

// A plane sample (8 or 16 bit).
inline int sample_at(const AVFrame *f, int p, int x, int y) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(AVPixelFormat(f->format));
    const std::uint8_t *row = f->data[p] + std::ptrdiff_t(y) * f->linesize[p];
    return d->comp[0].depth > 8 ? reinterpret_cast<const std::uint16_t *>(row)[x] : row[x];
}

inline lve::Project one_clip_project(const std::string &path, int w, int h, lve::Micros len = lve::kSecond) {
    lve::Project p;
    p.width = w;
    p.height = h;
    p.fps_num = 30;
    p.fps_den = 1;
    const int t = p.add_track(lve::TrackKind::Video, "Video 1");
    lve::Clip c;
    c.kind = lve::ClipKind::Media;
    c.path = path;
    c.name = "clip";
    c.in = 0;
    c.out = len;
    c.source_length = len;
    p.add_clip(t, c);
    return p;
}

}  // namespace tu
