// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_engine.hpp"

#include <cstdio>
#include <algorithm>
#include <deque>

namespace lve {

using Clock = std::chrono::steady_clock;

PreviewEngine::PreviewEngine(Project &project, std::mutex &project_mutex)
    : project_(project), project_mutex_(project_mutex) {
    thread_ = std::thread([this] { run(); });
}

PreviewEngine::~PreviewEngine() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void PreviewEngine::set_quality(double scale, bool proxies) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scale_ = scale;
        proxies_ = proxies;
        quality_changed_ = true;
        dirty_ = true;
    }
    cv_.notify_all();
}

void PreviewEngine::play() {
    playing_ = true;
    seek(position_);
}

void PreviewEngine::pause() { playing_ = false; }

std::uint64_t PreviewEngine::seek(Micros t) {
    std::uint64_t id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        seek_pending_ = true;
        seek_target_ = std::max<Micros>(0, t);
        id = ++seek_id_;
        seek_time_ = Clock::now();
    }
    cv_.notify_all();
    return id;
}

void PreviewEngine::refresh() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dirty_ = true;
    }
    cv_.notify_all();
}

PreviewFrame PreviewEngine::take() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    if (!has_latest_)
        return {};
    has_latest_ = false;
    return std::move(latest_);
}

PreviewStats PreviewEngine::stats() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    return stats_;
}

void PreviewEngine::publish(PreviewFrame f) {
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        stats_.last_render_ms = f.render_ms;
        ++stats_.rendered;
        if (f.seek_id)
            stats_.last_seek_ms = std::chrono::duration<double, std::milli>(Clock::now() - f.seek_requested).count();
        // A seek answer is never replaced by a later playback frame before
        // the GUI has seen it, so latency is measured on the right frame.
        if (!(has_latest_ && latest_.seek_id && !f.seek_id))
            latest_ = std::move(f);
        has_latest_ = true;
    }
    if (notify_)
        notify_();
}

void PreviewEngine::run() {
    std::deque<Clock::time_point> recent;
    Clock::time_point play_wall{};
    Micros play_base = 0;
    std::int64_t last_frame = -1;
    bool was_playing = false;

    for (;;) {
        bool do_seek = false, do_dirty = false, rebuild = false;
        Micros target = 0;
        std::uint64_t sid = 0;
        Clock::time_point stime{};
        double scale;
        bool proxies;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(playing_ ? 2 : 200),
                         [&] { return quit_ || seek_pending_ || dirty_ || playing_; });
            if (quit_)
                return;
            rebuild = quality_changed_;
            quality_changed_ = false;
            scale = scale_;
            proxies = proxies_;
            if (seek_pending_) {
                do_seek = true;
                seek_pending_ = false;
                target = seek_target_;
                sid = seek_id_;
                stime = seek_time_;
            }
            do_dirty = dirty_;
            dirty_ = false;
        }

        {
            std::lock_guard<std::mutex> plock(project_mutex_);
            if (!comp_ || project_.revision() != snapshot_.revision())
                snapshot_ = project_;
        }
        if (rebuild || !comp_) {
            CompositorOptions co;
            co.scale = scale;
            co.use_proxies = proxies;
            co.out_format = AV_PIX_FMT_RGBA;
            comp_ = std::make_unique<Compositor>(snapshot_, co);
        }
        const Micros duration = snapshot_.duration();
        const Micros frame_us = snapshot_.frame_time(1);

        Micros t;
        PreviewFrame out;
        if (do_seek) {
            t = std::min(target, std::max<Micros>(0, duration - frame_us));
            out.seek_id = sid;
            out.seek_requested = stime;
            play_wall = Clock::now();
            play_base = t;
        } else if (playing_) {
            if (!was_playing) {
                play_wall = Clock::now();
                play_base = position_;
            }
            std::int64_t k;
            if (uncapped_) {
                k = last_frame + 1;
            } else {
                const Micros now = play_base + std::chrono::duration_cast<std::chrono::microseconds>(
                                                   Clock::now() - play_wall)
                                                   .count();
                k = now / frame_us;
                if (k == last_frame) {
                    // Too early for the next frame: wait for it, or for a seek.
                    was_playing = true;
                    const Micros wait = std::max<Micros>(500, (k + 1) * frame_us - now);
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait_for(lock, std::chrono::microseconds(wait),
                                 [&] { return quit_ || seek_pending_ || dirty_ || quality_changed_; });
                    continue;
                }
                if (last_frame >= 0 && k > last_frame + 1) {
                    std::lock_guard<std::mutex> lock(frame_mutex_);
                    stats_.skipped += k - last_frame - 1;
                }
            }
            t = snapshot_.frame_time(k);
            if (t >= duration) {
                // Loop, so a benchmark can run longer than the project.
                t = 0;
                play_wall = Clock::now();
                play_base = 0;
                last_frame = -1;
            }
        } else if (do_dirty) {
            t = position_;
        } else {
            was_playing = false;
            continue;
        }
        was_playing = playing_;

        const auto r0 = Clock::now();
        try {
            out.frame = comp_->render(t);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "preview: %s\n", e.what());
            continue;
        }
        const auto r1 = Clock::now();
        out.render_ms = std::chrono::duration<double, std::milli>(r1 - r0).count();
        out.time = t;
        position_ = t;
        last_frame = t / frame_us;

        recent.push_back(r1);
        while (!recent.empty() && r1 - recent.front() > std::chrono::seconds(1))
            recent.pop_front();
        {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            stats_.render_fps = double(recent.size());
        }
        publish(std::move(out));
    }
}

}  // namespace lve
