// SPDX-License-Identifier: GPL-3.0-or-later

#include "frame_cache.hpp"

extern "C" {
#include <libavutil/imgutils.h>
}

#include <algorithm>
#include <cstdlib>
#include <unistd.h>

namespace lve {

std::size_t SharedFrameCache::available_ram() {
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long page = sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || page <= 0)
        return std::size_t(4) << 30;
    return std::size_t(pages) * std::size_t(page);
}

std::size_t SharedFrameCache::default_budget() {
    if (const char *env = std::getenv("LVE_FRAME_CACHE_MB"))
        return std::size_t(std::max(0, std::atoi(env))) << 20;
    const std::size_t ram = available_ram();
    if (ram < (std::size_t(5) << 30))
        return std::size_t(64) << 20;
    if (ram < (std::size_t(10) << 30))
        return std::size_t(128) << 20;
    // Round 4: hold about five seconds of 1080p YUV around the playhead.
    return std::size_t(384) << 20;
}

int SharedFrameCache::preroll_prepared_limit() {
    const std::size_t ram = available_ram();
    if (ram < (std::size_t(4) << 30))
        return 2;
    if (ram < (std::size_t(8) << 30))
        return 3;
    if (ram < (std::size_t(16) << 30))
        return 4;
    return 6;
}

SharedFrameCache &SharedFrameCache::preview() {
    static SharedFrameCache cache(default_budget());
    return cache;
}

SharedFrameCache::SharedFrameCache(std::size_t budget) : budget_(budget) {}

void SharedFrameCache::set_budget(std::size_t bytes) {
    std::lock_guard<std::mutex> lock(mu_);
    budget_ = bytes;
    trim_unlocked();
}

std::size_t SharedFrameCache::budget() const {
    std::lock_guard<std::mutex> lock(mu_);
    return budget_;
}

std::size_t SharedFrameCache::bytes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return bytes_;
}

void SharedFrameCache::set_preview_size(int w, int h) {
    std::lock_guard<std::mutex> lock(mu_);
    preview_w_ = w;
    preview_h_ = h;
}

FramePtr SharedFrameCache::maybe_scale(const AVFrame *f) {
    if (!f)
        return {};
    // Layer-pool workers store frames at the same time; the scaler is shared.
    std::lock_guard<std::mutex> lock(mu_);
    if (preview_w_ <= 0 || preview_h_ <= 0 || (f->width <= preview_w_ && f->height <= preview_h_))
        return ref_frame(f);
    const int dw = std::max(2, preview_w_ & ~1);
    const int dh = std::max(2, preview_h_ & ~1);
    FramePtr out = make_frame();
    out->width = dw;
    out->height = dh;
    out->format = f->format;
    if (av_frame_get_buffer(out.get(), 0) < 0)
        return ref_frame(f);
    sws_ = sws_getCachedContext(sws_, f->width, f->height, AVPixelFormat(f->format), dw, dh, AVPixelFormat(f->format),
                                SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_)
        return ref_frame(f);
    sws_scale(sws_, f->data, f->linesize, 0, f->height, out->data, out->linesize);
    av_frame_copy_props(out.get(), f);
    return out;
}

void SharedFrameCache::trim_unlocked() {
    while (!map_.empty() && bytes_ > budget_) {
        auto oldest = map_.begin();
        for (auto it = map_.begin(); it != map_.end(); ++it)
            if (it->second.tick < oldest->second.tick)
                oldest = it;
        bytes_ -= oldest->second.bytes;
        map_.erase(oldest);
    }
}

const AVFrame *SharedFrameCache::lookup(const void *owner, Micros t) {
    std::lock_guard<std::mutex> lock(mu_);
    if (map_.empty() || !owner)
        return nullptr;
    Key k{owner, t};
    auto it = map_.upper_bound(k);
    if (it == map_.begin())
        return nullptr;
    --it;
    if (it->first.owner != owner)
        return nullptr;
    const Micros next = it->second.next_pts;
    if (next != INT64_MIN && t >= next)
        return nullptr;
    if (next == INT64_MIN) {
        auto n = std::next(it);
        if (n != map_.end() && n->first.owner == owner && t >= n->first.pts)
            return nullptr;
        // Without a following frame, only serve a hit close to this pts.
        if (t > it->first.pts + 100000)
            return nullptr;
    }
    it->second.tick = ++tick_;
    ++hits_;
    return it->second.frame.get();
}

void SharedFrameCache::store(const void *owner, Micros pts, Micros next_pts, const AVFrame *f) {
    if (!owner || !f || !budget_)
        return;
    FramePtr scaled = maybe_scale(f);
    if (!scaled)
        return;
    const std::size_t b =
        std::size_t(std::max(0, av_image_get_buffer_size(AVPixelFormat(scaled->format), scaled->width, scaled->height, 1)));
    std::lock_guard<std::mutex> lock(mu_);
    if (b > budget_)
        return;
    Key k{owner, pts};
    auto it = map_.find(k);
    if (it != map_.end()) {
        bytes_ -= it->second.bytes;
        map_.erase(it);
    }
    // Previous frame of this owner now ends at pts.
    Key prevk{owner, pts};
    auto prev = map_.lower_bound(prevk);
    if (prev != map_.begin()) {
        --prev;
        if (prev->first.owner == owner && (prev->second.next_pts == INT64_MIN || prev->second.next_pts > pts))
            prev->second.next_pts = pts;
    }
    Entry e;
    e.frame = std::move(scaled);
    e.next_pts = next_pts;
    e.bytes = b;
    e.tick = ++tick_;
    bytes_ += b;
    map_.emplace(k, std::move(e));
    trim_unlocked();
}

void SharedFrameCache::drop(const void *owner) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.owner == owner) {
            bytes_ -= it->second.bytes;
            it = map_.erase(it);
        } else {
            ++it;
        }
    }
}

void SharedFrameCache::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    map_.clear();
    bytes_ = 0;
}

}  // namespace lve
