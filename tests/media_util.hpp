// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Small media makers for the engine tests: a video whose frames can be told
// apart by their pixels, and a sine tone, written with the app's own Writer.

#include "../src/engine/writer.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <cstring>
#include <functional>
#include <string>

namespace testmedia {

inline std::string temp_dir(const char *name) {
    gchar *d = g_dir_make_tmp(name, nullptr);
    std::string s = d ? d : "/tmp";
    g_free(d);
    return s;
}

// Luma at (x, y) of frame n. Chroma is neutral grey.
using Painter = std::function<int(int n, int x, int y)>;

// A video (and optionally a 440 Hz tone on its audio) of `frames` frames.
inline void make_video(const std::string &path, int w, int h, int frames, int fps, const Painter &paint,
                       int rotation = 0, bool audio = false, double tone_hz = 440.0) {
    lve::WriterOptions o;
    o.width = w;
    o.height = h;
    o.fps = AVRational{fps, 1};
    o.audio = audio;
    o.x264_preset = "ultrafast";
    o.crf = 12;
    o.gop = 10;
    o.rotation = rotation;
    lve::Writer wr(path, o);
    for (int n = 0; n < frames; ++n) {
        lve::FramePtr f = lve::make_frame();
        f->width = w;
        f->height = h;
        f->format = AV_PIX_FMT_YUV420P;
        av_frame_get_buffer(f.get(), 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                f->data[0][y * f->linesize[0] + x] = std::uint8_t(paint(n, x, y));
        for (int p = 1; p < 3; ++p)
            for (int y = 0; y < h / 2; ++y)
                std::memset(f->data[p] + y * f->linesize[p], 128, std::size_t(w / 2));
        f->pts = n;
        wr.video(f.get());
    }
    if (audio && wr.has_audio()) {
        const int fs = wr.audio_frame_size();
        const std::int64_t total = std::int64_t(frames) * 48000 / fps;
        for (std::int64_t s = 0; s < total; s += fs) {
            lve::FramePtr f = lve::make_frame();
            f->nb_samples = fs;
            f->format = wr.audio_format();
            f->sample_rate = 48000;
            AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_copy(&f->ch_layout, &st);
            av_frame_get_buffer(f.get(), 0);
            for (int i = 0; i < fs; ++i) {
                const float v = float(0.5 * std::sin(2 * M_PI * tone_hz * double(s + i) / 48000.0));
                if (f->format == AV_SAMPLE_FMT_FLTP) {
                    reinterpret_cast<float *>(f->extended_data[0])[i] = v;
                    reinterpret_cast<float *>(f->extended_data[1])[i] = v;
                } else {
                    reinterpret_cast<float *>(f->data[0])[2 * i] = v;
                    reinterpret_cast<float *>(f->data[0])[2 * i + 1] = v;
                }
            }
            f->pts = s;
            wr.audio(f.get());
        }
    }
    wr.finish();
}

// A stereo 48 kHz WAV of `seconds`, sample value from fn(sample index).
inline void make_audio(const std::string &path, double seconds, const std::function<float(std::int64_t)> &fn) {
    lve::WriterOptions o;
    o.video = false;
    o.audio = true;
    o.audio_codec = "pcm_s16le";
    lve::Writer wr(path, o);
    const int fs = wr.audio_frame_size() > 0 ? wr.audio_frame_size() : 1024;
    const std::int64_t total = std::int64_t(seconds * 48000);
    for (std::int64_t s = 0; s < total; s += fs) {
        lve::FramePtr f = lve::make_frame();
        f->nb_samples = fs;
        f->format = wr.audio_format();
        f->sample_rate = 48000;
        AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&f->ch_layout, &st);
        av_frame_get_buffer(f.get(), 0);
        for (int i = 0; i < fs; ++i) {
            const float v = s + i < total ? fn(s + i) : 0.f;
            if (f->format == AV_SAMPLE_FMT_S16) {
                reinterpret_cast<std::int16_t *>(f->data[0])[2 * i] = std::int16_t(v * 32767);
                reinterpret_cast<std::int16_t *>(f->data[0])[2 * i + 1] = std::int16_t(v * 32767);
            } else if (f->format == AV_SAMPLE_FMT_FLTP) {
                reinterpret_cast<float *>(f->extended_data[0])[i] = v;
                reinterpret_cast<float *>(f->extended_data[1])[i] = v;
            } else {
                reinterpret_cast<float *>(f->data[0])[2 * i] = v;
                reinterpret_cast<float *>(f->data[0])[2 * i + 1] = v;
            }
        }
        f->pts = s;
        wr.audio(f.get());
    }
    wr.finish();
}

// Average luma of a box in a YUV or RGBA frame (RGBA: the green channel).
inline double luma(const AVFrame *f, int x0, int y0, int w, int h) {
    double sum = 0;
    int n = 0;
    const bool rgba = f->format == AV_PIX_FMT_RGBA || f->format == AV_PIX_FMT_BGRA;
    for (int y = y0; y < y0 + h && y < f->height; ++y)
        for (int x = x0; x < x0 + w && x < f->width; ++x) {
            sum += rgba ? f->data[0][y * f->linesize[0] + 4 * x + 1] : f->data[0][y * f->linesize[0] + x];
            ++n;
        }
    return n ? sum / n : 0;
}

}  // namespace testmedia
