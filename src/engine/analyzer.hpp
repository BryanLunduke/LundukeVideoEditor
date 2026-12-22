// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Background work on imported media on low-priority threads (several files
// at once on idle cores, clips on the timeline first, paused while the
// preview plays): waveform peaks for the timeline, a thumbnail strip, and
// (for anything bigger than 720p) an all-intra proxy at half or a quarter
// of the source width (PF1) for smooth preview at any quality. Results are cached under ~/.cache/lunduke-video-editor,
// keyed by path, size and modification time, so a reopened project is ready
// at once. Export always reads the original files. Fix 6: conformed clips
// (deinterlaced, inverse telecined, blended, optical flow) get proxies of
// their conformed frames too, made after the media work.

#include "conform.hpp"
#include "timeline.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace lve {

// ~/.cache/lunduke-video-editor/<sub> (created). LVE_CACHE_DIR overrides
// the base, for tests.
std::string cache_dir(const std::string &sub);
// Review-1 M3: delete cached proxies, thumbnails, peaks, conform renders and
// baked grades nobody has used for `days` days (last access or change).
// They are all made again when needed. Returns how many files went.
std::size_t prune_cache(int days = 30);

struct ThumbStrip {
    std::string png;      // count frames side by side, each w x h
    int count = 0;
    int w = 0, h = 0;
    Micros interval = 0;  // source time between frames
};

struct AnalyzerStatus {
    int queued = 0;          // files waiting, including the current one
    std::string current;     // file name being worked on
    double progress = 0;     // of the current file, 0..1
    int proxies_ready = 0;
    int proxies_wanted = 0;
    bool stabilize = false;
    std::string stabilize_current;
    double stabilize_progress = 0;
};

// What finished for a media file. Thumbnails and peaks never need a
// compositor rebuild; a proxy or conform render does.
enum AnalyzeWhat : unsigned {
    AnalyzeNone = 0,
    AnalyzeThumbnails = 1u << 0,
    AnalyzePeaks = 1u << 1,
    AnalyzeProxy = 1u << 2,
    AnalyzeConform = 1u << 3,
    AnalyzeReload = 1u << 4,     // explicit decoder reopen (colour render, etc.)
    AnalyzeStabilize = 1u << 5,  // vidstab .trf ready: rebuild the preview graph
};

struct AnalyzeNotice {
    std::string path;
    unsigned what = AnalyzeNone;
};

// Coalesced analyzer results delivered on the UI thread.
struct MediaUpdate {
    unsigned what = AnalyzeNone;
    std::vector<std::string> paths;
    bool has(unsigned flag) const { return (what & flag) != 0; }
    bool needs_preview_rebuild() const {
        return has(AnalyzeProxy) || has(AnalyzeConform) || has(AnalyzeReload) || has(AnalyzeStabilize);
    }
    bool affects(const std::string &path) const {
        if (paths.empty())
            return true;
        return std::find(paths.begin(), paths.end(), path) != paths.end();
    }
};

class Analyzer {
public:
    Analyzer();
    ~Analyzer();
    Analyzer(const Analyzer &) = delete;
    Analyzer &operator=(const Analyzer &) = delete;

    void add(const MediaItem &item);
    // Project open: load disk caches on the worker and deliver peaks as they arrive.
    void add_async_cache(const MediaItem &item);
    void set_proxies(bool on);  // off: no new proxies are made
    // PF1: proxy size, 2 = Half or 4 = Quarter of the source width (kept
    // within 480..1920 px). Missing ones are queued.
    void set_proxy_divisor(int d);
    int proxy_divisor() const { return divisor_; }
    // Work on these files first (the clips on the timeline).
    void prioritize(const std::set<std::string> &paths);
    // On-screen clips first, then the rest of the timeline, then unused bin media.
    void prioritize(const std::set<std::string> &on_screen, const std::set<std::string> &on_timeline);
    // Hold all work (while the preview plays).
    void set_paused(bool on);
    bool paused() const { return paused_; }
    // The proxy width for a source width at a divisor.
    static int proxy_width(int source_width, int divisor);
    // Worker thread: something finished for `path` (use a Dispatcher).
    void set_notify(std::function<void(const AnalyzeNotice &)> fn);

    // Thread-safe queries. Empty / false until ready.
    std::string proxy_for(const std::string &path) const;
    // Fix 6: the proxy of a conformed clip (deinterlaced, inverse telecined,
    // blended or optical flow), or "" and it is queued (when proxies are on
    // and the file is big enough to want one). notify(path) when made.
    std::string conform_proxy_for(const std::string &path, const ConformPlan &plan);
    bool thumbs(const std::string &path, ThumbStrip &out) const;
    std::shared_ptr<const std::vector<std::uint8_t>> peaks(const std::string &path) const;  // 100 per second
    AnalyzerStatus status() const;
    // Waits until the queue is empty (tests, CLI). Returns false on timeout.
    bool wait_idle(int timeout_ms);
    // Tests: files still waiting, on-screen first.
    std::vector<std::string> queued_paths() const;

    static std::string key_for(const std::string &path);
    static bool wants_proxy(const MediaItem &item);
    static constexpr int kPeaksPerSecond = 100;

private:
    struct Result {
        std::string proxy;  // at the chosen size, else the other one
        ThumbStrip thumbs;
        std::shared_ptr<const std::vector<std::uint8_t>> peaks;
        bool want_proxy = false;
    };
    struct ConformJob {
        std::string path, file;
        ConformPlan plan;
        int width = 0;
    };
    void run();
    void work(const MediaItem &item);
    void run_peaks();
    bool make_peaks(const MediaItem &item);
    bool key_thumbs(const MediaItem &item, const std::string &tbase, const std::function<bool()> &stopping);
    bool load_cached(const MediaItem &item, Result &r) const;
    void notify(const std::string &path, unsigned what);
    void enqueue_cache_load(const MediaItem &item);
    void run_cache();
    int rank_of(const std::string &path) const;  // 0 on-screen, 1 timeline, 2 other
    void sort_queues();

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::string proxy_file(const MediaItem &m, int divisor) const;
    void wait_unpaused();

    std::deque<MediaItem> queue_;
    std::deque<ConformJob> conform_queue_;
    std::deque<MediaItem> peaks_queue_;  // item 1: the waveform lane
    std::deque<MediaItem> cache_queue_;  // disk cache loads, off the UI thread
    int peaks_busy_ = 0;
    int cache_busy_ = 0;
    std::set<std::string> conform_known_;  // conform proxy files queued, made or failed
    std::atomic<bool> quitting_{false};
    std::set<std::string> known_;
    std::set<std::string> working_;  // being worked on now
    std::map<std::string, MediaItem> items_;
    std::map<std::string, Result> results_;
    std::set<std::string> priority_;
    std::set<std::string> visible_;  // clips currently on screen
    std::string current_;
    std::atomic<double> progress_{0};
    int busy_ = 0;  // workers busy
    bool quit_ = false;
    std::atomic<bool> proxies_{true};
    std::atomic<bool> paused_{false};
    std::atomic<int> divisor_{2};
    std::function<void(const AnalyzeNotice &)> notify_;
    std::vector<std::thread> threads_;
};

}  // namespace lve
