// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Turns the picture tracks at a moment in time into one frame.
//
// Each segment of the timeline (a stretch where the same clips are visible)
// is compiled into one libavfilter graph: a buffer source per layer, scale and
// opacity per layer, an overlay chain bottom to top, and a format filter at the
// end. The preview and the export build the graph with the same code; only the
// scale (Full = 1.0, Half = 0.5) and the output pixel format differ.

#include "av.hpp"
#include "media.hpp"
#include "timeline.hpp"

#include <list>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lve {

struct CompositorOptions {
    double scale = 1.0;                        // 1.0 Full / export, 0.5 Half
    AVPixelFormat out_format = AV_PIX_FMT_RGBA;  // RGBA preview, YUV420P export
    bool use_proxies = false;                  // read <name>.proxy.mp4 when present
    int decoder_threads = 0;                   // 0 = FFmpeg picks
    // Decoders for clips more than this far from the frame being rendered
    // are closed, and their memory returned. Reopening costs a seek.
    Micros keep_window = 3 * kSecond;
};

struct RenderTimes {
    double decode_ms = 0;
    double graph_ms = 0;
    double build_ms = 0;  // non-zero when this frame compiled a new graph
};

class Compositor {
public:
    Compositor(const Project &project, CompositorOptions options);
    ~Compositor();
    Compositor(const Compositor &) = delete;
    Compositor &operator=(const Compositor &) = delete;

    // The composited picture at timeline time t. Never null.
    FramePtr render(Micros t);

    int width() const { return cw_; }
    int height() const { return ch_; }
    const RenderTimes &last_times() const { return times_; }
    int graphs_built() const { return graphs_built_; }
    std::size_t open_decoders() const { return sources_.size(); }
    // The filter graph text for the segment at t (for logs and tests).
    std::string describe(Micros t);

    // Proxy file for a media path (sample.mp4 -> sample.proxy.mp4).
    static std::string proxy_path(const std::string &path);

private:
    struct Graph {
        AVFilterGraph *graph = nullptr;
        std::vector<AVFilterContext *> inputs;  // one per layer, plus bg if used
        std::vector<int> input_clip;            // clip id per input; 0 = black bg
        AVFilterContext *sink = nullptr;
        std::int64_t pts = 0;
        std::string key;
        std::string text;
        ~Graph() { avfilter_graph_free(&graph); }
    };

    struct Input {
        int clip = 0;  // 0 = black background
        int w = 0, h = 0;
        AVPixelFormat fmt = AV_PIX_FMT_NONE;
        AVRational sar{1, 1};
    };

    Graph *graph_for(Micros t, const std::vector<Layer> &layers);
    std::unique_ptr<Graph> build(const std::vector<Layer> &layers, const std::string &key);
    VideoSource &source(const Clip &clip);
    const AVFrame *still(const Clip &clip);
    void evict(Micros t);

    const Project &project_;
    CompositorOptions opt_;
    int cw_ = 0, ch_ = 0;
    std::map<int, std::unique_ptr<VideoSource>> sources_;
    std::map<int, std::pair<std::uint64_t, FramePtr>> stills_;  // clip -> (revision, frame)
    std::list<std::unique_ptr<Graph>> graphs_;                   // most recent first
    FramePtr black_;
    RenderTimes times_;
    int graphs_built_ = 0;
};

}  // namespace lve
