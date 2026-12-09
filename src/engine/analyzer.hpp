// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Background work on imported media, one file at a time on a low-priority
// thread: waveform peaks for the timeline, a thumbnail strip, and (for
// anything bigger than 720p) a 960x540 all-intra proxy for smooth Half and
// Quarter preview. Results are cached under ~/.cache/lunduke-video-editor,
// keyed by path, size and modification time, so a reopened project is ready
// at once. Export always reads the original files.

#include "timeline.hpp"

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
};

class Analyzer {
public:
    Analyzer();
    ~Analyzer();
    Analyzer(const Analyzer &) = delete;
    Analyzer &operator=(const Analyzer &) = delete;

    void add(const MediaItem &item);
    void set_proxies(bool on);  // off: no new proxies are made
    // Worker thread: something finished for `path` (use a Dispatcher).
    void set_notify(std::function<void(const std::string &path)> fn);

    // Thread-safe queries. Empty / false until ready.
    std::string proxy_for(const std::string &path) const;
    bool thumbs(const std::string &path, ThumbStrip &out) const;
    std::shared_ptr<const std::vector<std::uint8_t>> peaks(const std::string &path) const;  // 100 per second
    AnalyzerStatus status() const;
    // Waits until the queue is empty (tests, CLI). Returns false on timeout.
    bool wait_idle(int timeout_ms);

    static std::string key_for(const std::string &path);
    static bool wants_proxy(const MediaItem &item);
    static constexpr int kPeaksPerSecond = 100;

private:
    struct Result {
        std::string proxy;
        ThumbStrip thumbs;
        std::shared_ptr<const std::vector<std::uint8_t>> peaks;
        bool want_proxy = false;
    };
    void run();
    void work(const MediaItem &item);
    bool load_cached(const MediaItem &item, Result &r) const;
    void notify(const std::string &path);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::deque<MediaItem> queue_;
    std::set<std::string> known_;
    std::map<std::string, Result> results_;
    std::string current_;
    std::atomic<double> progress_{0};
    bool busy_ = false;
    bool quit_ = false;
    std::atomic<bool> proxies_{true};
    std::function<void(const std::string &)> notify_;
    std::thread thread_;
};

}  // namespace lve
