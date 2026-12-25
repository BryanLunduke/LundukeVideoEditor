// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Turns the picture tracks at a moment in time into one frame.
//
// Each segment of the timeline (a stretch where the same clips are visible)
// is compiled into one libavfilter graph: a buffer source per layer; crop,
// scale and the clip's effects per layer; an alpha plane per layer whose
// opacity changes (fades, crossfades); an overlay chain bottom to top; and a
// format filter at the end. The preview and the export build the graph with
// the same code; only the scale (Full 1.0, Half 0.5, Quarter 0.25, or the
// export size) and the output pixel format differ.
//
// Opacity and text animation change every frame without a new graph: the
// alpha plane is a separate input, and the overlay position is a command.
// Transitions use the same two tools: a crossfade or dip changes the alpha
// plane, a wipe fills it with a moving soft edge, a slide moves the overlay,
// and a dip adds one solid-colour layer between the two clips.

#include "av.hpp"
#include "colour.hpp"
#include "conform.hpp"
#include "effects.hpp"
#include "grade.hpp"
#include "media.hpp"
#include "timeline.hpp"
#include "nested_sig.hpp"

#include <functional>
#include <list>
#include <map>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace lve {

struct CompositorOptions {
    double scale = 1.0;                          // output size / project size
    AVPixelFormat out_format = AV_PIX_FMT_RGBA;  // RGBA preview, YUV420P export
    // Proxy file for a media path, or "" for none. Used when set.
    std::function<std::string(const std::string &)> proxy_for;
    // Fix 6: proxy for a conformed clip (Analyzer::conform_proxy_for), "" for none.
    std::function<std::string(const std::string &, const ConformPlan &)> conform_proxy_for;
    int decoder_threads = 0;  // 0 = FFmpeg picks
    // Perf round 1 (item 8): recent decoded frames kept per video source,
    // for stepping and scrubbing backwards. 0 for export (it only goes forward).
    // Round 2: preview uses a shared global budget (see SharedFrameCache);
    // this value is the per-source fallback when shared_cache is false.
    int frame_cache_mb = 48;
    bool shared_cache = false;
    // Decoders for clips more than this far from the frame being rendered
    // are closed, and their memory returned. Reopening costs a seek.
    Micros keep_window = 3 * kSecond;
    bool effects = true;  // false: the "before" side of Before / After
    bool fast_scaling = false;  // bilinear instead of bicubic (preview)
    // Perf round 1 (item 12): decode originals as drafts (no deblocking,
    // fast decoder paths), for Half and Quarter preview. Never in export.
    // LVE_DRAFT_DECODE=0 turns it off.
    bool draft_decode = false;
    // Round 4: slice threads so a random preview seek returns sooner.
    bool slice_threads = false;
    // Working space precision: 8 or 10 bits, chroma 420, 422 or 444 (FW4).
    // Every layer is converted to BT.709 limited range in this format
    // before compositing (FW1).
    int depth = 8;
    int chroma = 420;
    // A .cube LUT applied last to the whole picture (PW1), "" = none.
    std::string output_lut;
    // Preview / Half / Quarter: lighter denoise, and (with gpu_grade) skip
    // baking .cube files into the filter graph.
    bool preview = false;
    // Live preview: leave grades off the graph so a slider drag does not
    // rebuild it. The look is applied later (GPU 3D LUT or CPU fallback).
    bool gpu_grade = false;
    // Export: bake the 33-point LUT in RAM and apply it in memory. No .cube
    // file and no lut3d graph. 10-bit falls back to the lut3d path.
    bool ram_grade = false;
};

// A solid colour frame (0xRRGGBB) in a working format (BT.709 limited).
FramePtr solid_frame(int w, int h, AVPixelFormat fmt, std::uint32_t rgb);

struct RenderTimes {
    double decode_ms = 0;
    double graph_ms = 0;
    double build_ms = 0;  // non-zero when this frame compiled a new graph
};

// Where a layer lands in the output, before rotation.
struct Placement {
    int w = 2, h = 2, x = 0, y = 0;
};

// Size and position of a media or image layer. sw x sh is the source size
// (after crop), sar its pixel aspect.
Placement place_picture(const Project &p, const Clip &c, int sw, int sh, AVRational sar, double scale, bool media);

class Compositor {
public:
    Compositor(const Project &project, CompositorOptions options);
    ~Compositor();
    Compositor(const Compositor &) = delete;
    Compositor &operator=(const Compositor &) = delete;

    // The composited picture at timeline time t. Never null, never throws
    // for a missing or broken file (that layer is left out).
    FramePtr render(Micros t);

    int width() const { return cw_; }
    int height() const { return ch_; }
    const RenderTimes &last_times() const { return times_; }
    int graphs_built() const { return graphs_built_; }
    // Perf round 3: frames that skipped the filter graph (straight cut).
    int fast_frames() const { return fast_frames_; }
    // Perf round 1 (item 4): graphs kept across an edit (commands instead of a rebuild).
    int graphs_retargeted() const { return graphs_retargeted_; }
    // Perf round 1 (item 10): show the keyframe at or before each clip's
    // time instead of decoding up to the exact frame (a fast first picture
    // while the playhead is dragged; the exact frame follows).
    void set_keyframe_scrub(bool on) { keyframe_scrub_ = on; }
    std::size_t open_decoders() const { return sources_.size(); }
    // Perf round 5B: the 3D LUT the last gpu_grade frame still needs, or null.
    std::shared_ptr<const Lut3D> preview_lut() const { return preview_lut_; }
    // Mixed-grade transition: two layer looks for the GPU compositor.
    bool mixed_gpu_grade() const { return mixed_gpu_; }
    std::shared_ptr<const Lut3D> preview_lut_b() const { return preview_lut_b_; }
    // Adjustment layers and the output LUT, applied after the mixed composite.
    std::shared_ptr<const Lut3D> preview_lut_post() const { return preview_lut_post_; }
    FramePtr preview_layer_a() const { return preview_layer_a_ ? ref_frame(preview_layer_a_.get()) : FramePtr{}; }
    FramePtr preview_layer_b() const { return preview_layer_b_ ? ref_frame(preview_layer_b_.get()) : FramePtr{}; }
    FramePtr preview_alpha_a() const { return preview_alpha_a_ ? ref_frame(preview_alpha_a_.get()) : FramePtr{}; }
    FramePtr preview_alpha_b() const { return preview_alpha_b_ ? ref_frame(preview_alpha_b_.get()) : FramePtr{}; }
    double preview_mix() const { return preview_mix_; }
    int layer_pool_jobs() const { return layer_pool_jobs_; }
    bool graph_cached_for(Micros t);
    // While playing forward: open the next clip that starts within `ahead`
    // of t on a helper thread, so its cut doesn't stall (P4). Cheap to call
    // every frame.
    void preroll(Micros t, Micros ahead);
    // Reverse playback: preroll looks at the previous cut, and sources keep
    // a GOP ring so backward steps do not re-decode.
    void set_reverse(bool on) { reverse_ = on; }
    // Paths that could not be read.
    const std::set<std::string> &offline() const { return offline_paths_; }
    // The filter graph text for the segment at t (for logs and tests).
    std::string describe(Micros t);

private:
    struct LayerInput {
        int clip = 0;  // 0 = black background
        bool outgoing = false;
        bool still = false;
        bool adjust = false;  // an adjustment layer: no input, a grade on the composite
        bool vidstab = false;  // vidstabtransform needs source-time PTS, then sequential again
        ColourTags tags;  // media layers: what the source is converted from
        AVFilterContext *src = nullptr;
        AVFilterContext *alpha = nullptr;  // gray plane input, media layers with changing opacity
        int w = 0, h = 0;                  // declared input size
        AVPixelFormat fmt = AV_PIX_FMT_NONE;
        int aw = 0, ah = 0;  // alpha plane size
        std::string overlay;  // filter instance name, "" for the base
        int x = 0, y = 0;     // overlay position without animation
        int sent_x = INT32_MIN, sent_y = INT32_MIN;
        std::int64_t alpha_key = -1;  // opacity and wipe edge the alpha plane was filled for
        FramePtr alpha_frame;
        std::int64_t still_key = -1;
        FramePtr still_scaled;
        // A dip transition's solid layer, drawn under the incoming clip:
        // dip_for is that clip's id (clip stays 0), at dip_x, dip_y.
        int dip_for = 0;
        std::uint32_t dip_rgb = 0;
        int dip_x = 0, dip_y = 0;
        FramePtr solid;
        // Zoom keyframes (P5). built_zoom: the zoom baked into the graph.
        // zoom_live: the scale filter `scaler` is resized per frame instead,
        // from the unzoomed placement base_*; sent_w/h is its size now.
        double built_zoom = 1.0;
        bool zoom_live = false;
        // Item 6: stills converted to the working format outside the graph.
        bool preconv = false;
        std::shared_ptr<AVFilterGraph> conv_graph;
        int conv_w = 0, conv_h = 0;
        std::int64_t conv_pts = 0;
        FramePtr conv, conv_src;
        std::string scaler;
        int base_x = 0, base_y = 0, base_w = 0, base_h = 0;
        int sent_w = 0, sent_h = 0;
    };
    struct Graph {
        AVFilterGraph *graph = nullptr;
        std::vector<LayerInput> inputs;
        AVFilterContext *sink = nullptr;
        std::int64_t pts = 0;
        std::string key;
        std::string text;
        std::uint64_t rev = 0;           // project revision it was made for
        std::vector<std::string> names;  // parsed filter instances, in order
        ~Graph() { avfilter_graph_free(&graph); }
    };

    Graph *graph_for(const std::vector<Layer> &layers);
    std::unique_ptr<Graph> build(const std::vector<Layer> &layers, const std::string &key, Graph *reuse = nullptr);
    bool retarget(Graph &g, const std::string &desc);
    const AVFrame *preconvert(LayerInput &in, const AVFrame *f);
    static int filter_threads();
    FrameSource &source(const Clip &clip);
    // The colour tags a layer is converted from (file tags, guesses).
    ColourTags layer_colour(const Clip &clip, FrameSource &src) const;
    AVPixelFormat alpha_fmt() const;
    // Joins a picture and a gray alpha plane (8-bit alphamerge, 10-bit mergeplanes).
    std::string alpha_join(const std::string &pic, const std::string &alpha, const std::string &out,
                           const std::string &si) const;
    const AVFrame *still(const Clip &clip);
    std::vector<Layer> usable(const std::vector<Layer> &layers);
    void evict(Micros t);
    // Review-1 P8: each clip's time span with its transition lead and tail,
    // worked out once per project revision instead of per source per frame.
    struct Span {
        Micros start = 0, end = 0, lead = 0, tail = 0;
    };
    void update_spans();
    std::map<int, Span> spans_;
    std::uint64_t spans_rev_ = 0;
    bool spans_valid_ = false;
    FramePtr conform(const AVFrame *f, int w, int h, AVPixelFormat fmt);
    // Straight-cut fast path: one fitted media layer, no effects, graph skipped.
    FramePtr try_fast(const std::vector<Layer> &layers, Micros t);
    FramePtr try_fx(const std::vector<Layer> &layers, Micros t);
    void finish_scanlines(FramePtr &out, const std::vector<Layer> &layers);

    const Project &project_;
    CompositorOptions opt_;
    int cw_ = 0, ch_ = 0;
    std::map<int, std::unique_ptr<FrameSource>> sources_;
    AVPixelFormat work_ = AV_PIX_FMT_YUV420P;       // the working format
    AVPixelFormat work_alpha_ = AV_PIX_FMT_YUVA420P;
    std::map<int, std::string> source_paths_;
    NestedSignatures nested_sigs_;  // the clip path (and conform) each source was opened for
    struct PlanInfo {
        ConformPlan plan;
        int field_order = 0;
        double fps = 0;
        bool cache_used = false;
    };
    std::map<int, PlanInfo> plans_;  // FW11, per open source
    // Opening a media clip's frames (see open_source), and the preroll
    // thread that does it ahead of a cut (P4).
    struct Opener {
        std::function<std::string(const std::string &)> proxy_for;
        std::function<std::string(const std::string &, const ConformPlan &)> conform_proxy_for;
        int threads = 0;
        std::size_t cache_bytes = 0;
        bool draft = false;
        bool slice = false;
        bool shared = false;
        int cache_w = 0, cache_h = 0;
    };
    struct Opened {
        std::unique_ptr<FrameSource> src;
        std::string key;
        bool has_plan = false;
        PlanInfo info;
    };
    struct Prepared {
        std::string path;
        Opened opened;
    };
    struct PrepJob {
        Clip clip;
        double fps = 0;
        Opener op;
    };
    Opener opener() const;
    static Opened open_source(const Clip &clip, double project_fps, const Opener &op);
    void install(int id, Opened &&o);
    bool take_prepared(const Clip &clip);
    void prep_run();
    void stop_preroll();
    std::mutex prep_mutex_;
    std::condition_variable prep_cv_;
    std::thread prep_thread_;
    std::unique_ptr<PrepJob> prep_job_;
    std::map<int, Prepared> prepared_;
    std::size_t max_prepared() const;
    bool prep_quit_ = false;
    std::map<int, std::pair<std::string, FramePtr>> stills_;  // clip -> (content key, frame)
    std::map<std::string, std::pair<int, int>> image_sizes_;
    std::map<int, std::string> offline_clips_;  // clip -> the path that failed (a relinked clip gets another try)
    std::set<std::string> offline_paths_;
    std::list<std::unique_ptr<Graph>> graphs_;  // most recent first
    FramePtr black_;
    SwsContext *conform_sws_ = nullptr;
    SwsContext *fast_sws_ = nullptr;
    SwsContext *place_sws_ = nullptr;
    SwsContext *place_scale_sws_ = nullptr;
    RenderTimes times_;
    int graphs_built_ = 0;
    int graphs_retargeted_ = 0;
    int fast_frames_ = 0;
    bool keyframe_scrub_ = false;
    Micros now_ = 0;  // the time being rendered (zoom keyframes)
    // Captions draw as a view of their clip in the track's style (see
    // caption_view); clip_of finds the view, or the clip itself.
    std::map<int, Clip> views_;
    std::vector<Layer> with_views(std::vector<Layer> layers);
    const Clip &clip_of(int id) const;
    // A clip's zoom keyframe value now, in steps of 0.2 % (graphs are
    // rebuilt as it changes).
    double zoom_of(const Clip &c) const;
    bool gpu_grade_frame(const std::vector<Layer> &layers, Micros t);
    std::shared_ptr<const Lut3D> preview_lut_;
    std::shared_ptr<const Lut3D> preview_lut_b_;
    std::shared_ptr<const Lut3D> preview_lut_post_;
    bool skip_grade_ = false;
    bool mixed_gpu_ = false;
    FramePtr preview_layer_a_, preview_layer_b_;
    FramePtr preview_alpha_a_, preview_alpha_b_;
    std::vector<FramePtr> preview_layers_;
    std::vector<std::shared_ptr<const Lut3D>> preview_layer_luts_;
    double preview_mix_ = 0;
    bool reverse_ = false;
    int layer_pool_jobs_ = 0;
    void capture_mixed_layers(const std::vector<Layer> &layers, Micros t, const FramePtr &composite);
    bool mixed_gpu_safe(const std::vector<Layer> &layers) const;
    FramePtr place_layer_rgba(const Layer &layer, Micros t);

    // Persistent workers for layered decode (no per-frame thread spawn).
    struct LayerPool {
        std::mutex mu;
        std::condition_variable cv;
        std::vector<std::thread> threads;
        std::function<void()> job;
        int pending = 0;
        int done = 0;
        int gen = 0;
        bool quit = false;
        void start(int n);
        void stop();
        void run_n(int n, const std::function<void(int)> &fn);
    };
    LayerPool pool_;
};

}  // namespace lve
