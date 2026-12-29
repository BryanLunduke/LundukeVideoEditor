// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared preview frame cache (perf round 2): one memory budget for every
// open source, frames stored at preview resolution and looked up by
// timestamp so scrubbing back and forth over the same region hits RAM
// instead of decoding again.

#include "av.hpp"
#include "timeline.hpp"

#include <cstddef>
#include <map>
#include <mutex>

namespace lve {

class SharedFrameCache {
public:
    static SharedFrameCache &preview();

    explicit SharedFrameCache(std::size_t budget);
    SharedFrameCache(const SharedFrameCache &) = delete;
    SharedFrameCache &operator=(const SharedFrameCache &) = delete;

    void set_budget(std::size_t bytes);
    std::size_t budget() const;
    std::size_t bytes() const;
    int hits() const { return hits_; }

    // Last stored frame of `owner` with pts <= t, when the next stored pts
    // is past t (or this is the newest frame of a run that covers t).
    // Returns an owning clone so the picture stays valid if another thread
    // stores, drops, or trims the cache while the caller is still reading.
    FramePtr lookup(const void *owner, Micros t);
    void store(const void *owner, Micros pts, Micros next_pts, const AVFrame *f);
    void drop(const void *owner);
    void clear();

    // Preview-resolution cap (0 = keep native). Frames larger than this
    // are scaled down before they enter the cache.
    void set_preview_size(int w, int h);
    int preview_width() const { return preview_w_; }
    int preview_height() const { return preview_h_; }

    // Sensible default from installed RAM: 64 MB on small machines, up to
    // 256 MB. LVE_FRAME_CACHE_MB overrides.
    static std::size_t default_budget();
    static std::size_t available_ram();
    static int preroll_prepared_limit();

private:
    struct Key {
        const void *owner = nullptr;
        Micros pts = 0;
        bool operator<(const Key &o) const {
            if (owner != o.owner)
                return owner < o.owner;
            return pts < o.pts;
        }
    };
    struct Entry {
        FramePtr frame;
        Micros next_pts = INT64_MIN;
        std::size_t bytes = 0;
        std::uint64_t tick = 0;
    };
    void trim_unlocked();
    FramePtr maybe_scale(const AVFrame *f);

    mutable std::mutex mu_;
    std::map<Key, Entry> map_;
    std::size_t budget_ = 0;
    std::size_t bytes_ = 0;
    std::uint64_t tick_ = 0;
    int hits_ = 0;
    int preview_w_ = 0, preview_h_ = 0;
    SwsContext *sws_ = nullptr;
};

}  // namespace lve
