// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Frame-rate and interlace conform (FW11).
//
// A clip whose footage is interlaced, telecined, or at a different frame
// rate to the film can be read through a small per-clip filter graph:
// bwdif (deinterlace, one frame per frame), fieldmatch + decimate (inverse
// telecine back to the film frames) and framerate (blend neighbouring
// frames to the film's rate). These run as the frames are read, in preview
// and export alike. Optical flow (minterpolate) is far too slow for that,
// so it is rendered once to a cached ProRes 422 10-bit file, used by both;
// until it exists the preview blends, and export renders it first.
//
// detect_scan() runs idet over a stretch of the file to tell progressive,
// interlaced (and which field first) and telecined footage apart.

#include "av.hpp"
#include "media.hpp"
#include "timeline.hpp"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>

namespace lve {

// What to do to a clip's frames. Empty filters = read the file as it is.
struct ConformPlan {
    std::string filters;     // run as the frames are read
    std::string cache;       // optical flow: the rendered file (may not exist yet)
    std::string cache_filters;  // what renders the cache
    double out_fps = 0;      // framerate / minterpolate target (source frames per second)
    bool deinterlace = false, ivtc = false;
};

// field_order: the file's (AVFieldOrder). source_fps: the file's rate.
// project_fps * clip speed is the rate the film needs source frames at.
ConformPlan conform_plan(const Clip &c, int field_order, double source_fps, double project_fps);

// A FrameSource that reads another one through a conform filter graph.
class ConformSource : public FrameSource {
public:
    ConformSource(std::unique_ptr<VideoSource> inner, std::string filters);
    ~ConformSource() override;
    const AVFrame *frame_at(Micros t) override;
    int width() const override { return inner_->width(); }
    int height() const override { return inner_->height(); }
    AVPixelFormat pix_fmt() const override { return inner_->pix_fmt(); }
    AVRational sar() const override { return inner_->sar(); }
    ColourTags colour() const override { return inner_->colour(); }
    bool failed() const { return failed_; }

private:
    void reset(Micros t);
    bool build(const AVFrame *first);
    void push(const AVFrame *f, Micros pts);
    void pull();
    void flush();

    std::unique_ptr<VideoSource> inner_;
    std::string filters_;
    AVFilterGraph *graph_ = nullptr;
    AVFilterContext *in_ = nullptr, *out_ = nullptr;
    std::deque<FramePtr> queue_;  // filtered frames, pts in microseconds, ascending
    Micros start_ = INT64_MIN;    // the earliest time the queue is good for
    Micros fed_ = INT64_MIN;      // pts of the last frame fed
    bool eof_ = false;
    bool failed_ = false;
    AVRational rate_{0, 1};
};

// The scan type of a file, from idet over up to `frames` frames from 10 %
// in. field: 1 progressive, 2 top field first, 3 bottom field first,
// 4 telecined (Interpret::field values); 0 = could not tell.
struct ScanInfo {
    int field = 0;
    int frames = 0;
    int progressive = 0, tff = 0, bff = 0, undetermined = 0;
    int repeated = 0;  // frames with a repeated field (telecine)
    int stored_order = 0;  // AVFieldOrder in the file
};
// STOP (optional) ends the scan early, for a window that is closing.
ScanInfo detect_scan(const std::string &path, int frames = 240, const std::atomic<bool> *stop = nullptr);
const char *scan_name(int field);

// Optical-flow cache: render `path` through plan.cache_filters into
// plan.cache (atomically). progress 0..1 (called on this thread); stop
// cancels. False with a reason. Fix 6: the clip is cut into `threads`
// stretches (0 = conform_render_threads()) rendered side by side, each fed
// three source frames early so minterpolate has the same neighbours as in
// one render (the frames come out identical), then joined.
bool render_conform_cache(const std::string &path, const ConformPlan &plan,
                          const std::function<void(double)> &progress, const std::atomic<bool> *stop,
                          std::string *error, int threads = 0);
int conform_render_threads();

// Fix 6: a preview proxy of a conformed clip: its frames as the preview
// would read them (the optical-flow render when it exists, else the
// plan's filters on the original), at the conform's rate, `width` wide,
// all-intra H.264 (as media proxies). The file name changes with the plan
// and with the optical-flow render appearing, so a stale one is never used.
std::string conform_proxy_file(const std::string &path, const ConformPlan &plan, int width);
// Is there anything to make a conform proxy of?
bool conform_proxy_wanted(const ConformPlan &plan);
// Renders it (atomically). wait() is called between frames (the analyzer
// pauses there while the preview plays); progress 0..1.
bool render_conform_proxy(const std::string &path, const ConformPlan &plan, int width, const std::string &dst,
                          const std::atomic<bool> *stop, const std::function<void()> &wait, std::string *error,
                          const std::function<void(double)> &progress = nullptr);

}  // namespace lve
