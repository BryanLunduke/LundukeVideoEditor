// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_engine.hpp"
#include "frame_clock.hpp"

#include <glib.h>

#include "../engine/audio_mixer.hpp"
#include "../engine/history.hpp"
#include "../engine/shuttle_audio.hpp"
#include "audio_output.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#ifdef __linux__
#include <sys/prctl.h>
#endif

namespace lve {

using Clock = std::chrono::steady_clock;

namespace {

std::int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

}  // namespace

PreviewEngine::PreviewEngine(Project &project, std::mutex &project_mutex)
    : project_(project), project_mutex_(project_mutex) {
    thread_ = std::thread([this] {
#ifdef __linux__
        prctl(PR_SET_NAME, "lve-preview", 0, 0, 0);
#endif
        run();
    });
    warm_thread_ = std::thread([this] {
#ifdef __linux__
        prctl(PR_SET_NAME, "lve-audio-warm", 0, 0, 0);
#endif
        std::string err;
        if (!out_.open(&err)) {
            out_failed_ = true;
            sound_ok_ = false;
            std::lock_guard<std::mutex> lock(error_mutex_);
            sound_error_ = err;
            return;
        }
        // 0.1 s of silence gets the server's stream running.
        std::vector<float> silence(2 * 4800, 0.f);
        out_.write(silence.data(), 4800);
    });
}

PreviewEngine::~PreviewEngine() {
    stop_audio();
    if (warm_thread_.joinable())
        warm_thread_.join();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void PreviewEngine::set_quality(double scale) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scale_ = scale;
        rebuild_ = true;
        dirty_ = true;
    }
    cv_.notify_all();
}

void PreviewEngine::set_use_proxies(bool on) {
    if (use_proxies_.exchange(on) == on)
        return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rebuild_ = true;
        dirty_ = true;
    }
    cv_.notify_all();
}

void PreviewEngine::set_conform_proxy_lookup(std::function<std::string(const std::string &, const ConformPlan &)> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    conform_proxy_for_ = std::move(fn);
    rebuild_ = true;
    dirty_ = true;
}

void PreviewEngine::set_proxy_lookup(std::function<std::string(const std::string &)> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    proxy_for_ = std::move(fn);
    rebuild_ = true;
    dirty_ = true;
}

void PreviewEngine::media_changed() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rebuild_ = true;
        dirty_ = true;
    }
    cv_.notify_all();
}

void PreviewEngine::set_compare(bool on) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        compare_ = on;
        rebuild_ = true;
        dirty_ = true;
    }
    cv_.notify_all();
}

void PreviewEngine::set_compare_split(double f) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        compare_split_ = std::clamp(f, 0.0, 1.0);
        dirty_ = true;
    }
    cv_.notify_all();
}

std::string PreviewEngine::sound_error() {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return sound_error_;
}

void PreviewEngine::stop_audio() {
    audio_stop_ = true;
    if (audio_thread_.joinable())
        audio_thread_.join();
    audio_running_ = false;
    meters_[0] = meters_[1] = 0.f;
}

void PreviewEngine::play(double speed) {
    stop_audio();
    const Micros start = position_;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        speed_ = speed;
        playing_ = true;
        ++play_session_;
        ended_ = false;
    }
    shuttle_audio_ = false;
    if (!uncapped_ && std::fabs(speed) > 1e-6) {
        audio_stop_ = false;
        audio_clock_ = start;
        audio_clock_wall_ = 0;
        audio_running_ = true;
        audio_seek_ = false;
        if (std::fabs(speed - 1.0) < 1e-6) {
            audio_thread_ = std::thread([this, start] { audio_run(start); });
        } else {
            shuttle_audio_ = true;
            audio_thread_ = std::thread([this, start, speed] { shuttle_run(start, speed); });
        }
    }
    cv_.notify_all();
}

void PreviewEngine::pause() {
    playing_ = false;
    stop_audio();
    cv_.notify_all();
}

std::uint64_t PreviewEngine::seek(Micros t) {
    std::uint64_t id;
    t = std::max<Micros>(0, t);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        seek_pending_ = true;
        seek_target_ = t;
        id = ++seek_id_;
        seek_time_ = Clock::now();
        last_seek_us_ = now_us();
        ++play_session_;
    }
    position_ = t;
    if (playing_ && audio_running_) {
        // Sound carries on from the new place: the running thread seeks its
        // mixer (no new thread, no reopening every source).
        audio_clock_wall_ = 0;
        audio_clock_ = t;
        audio_seek_to_ = t;
        audio_seek_ = true;
    }
    cv_.notify_all();
    return id;
}

bool PreviewEngine::scrubbing() const {
    const std::int64_t t = last_seek_us_.load();
    return t > 0 && now_us() - t < 300000;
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

void PreviewEngine::audio_run(Micros start) {
    loudness_.reset();  // each play is measured from its start
    Project snap;
    {
        std::lock_guard<std::mutex> lock(project_mutex_);
        snap = project_;
    }
    std::unique_ptr<AudioMixer> mixer;
    try {
        mixer = std::make_unique<AudioMixer>(snap, AV_SAMPLE_FMT_FLT, 1024);
        mixer->seek(start);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "preview audio: %s\n", e.what());
        audio_running_ = false;
        return;
    }
    if (warm_thread_.joinable())
        warm_thread_.join();
    AudioOutput &out = out_;
    bool device = out.is_open() && !out_failed_;
    if (!device && !out_failed_) {
        std::string err;
        device = out.open(&err);
        if (!device) {
            out_failed_ = true;
            std::lock_guard<std::mutex> lock(error_mutex_);
            sound_error_ = err;
        }
    }
    sound_ok_ = device;
    // What was written before this run (still in the buffer or heard).
    std::int64_t base_written = out.written();
    const Micros duration = snap.duration();
    std::int64_t wall0 = now_us();
    const bool debug = g_getenv("LVE_DEBUG_AUDIO") != nullptr;
    std::int64_t written = 0;
    std::vector<float> buf;
    while (!audio_stop_) {
        {
            std::lock_guard<std::mutex> lock(project_mutex_);
            if (project_.revision() != snap.revision()) {
                snap = project_;
                mixer->project_changed();
            }
        }
        if (audio_seek_.exchange(false)) {
            start = audio_seek_to_;
            try {
                mixer->seek(start);
            } catch (const std::exception &e) {
                std::fprintf(stderr, "preview audio: %s\n", e.what());
                break;
            }
            // Count from here, as a fresh run would.
            base_written = out.written();
            wall0 = now_us();
            written = 0;
            audio_clock_ = start;
        }
        FramePtr f;
        try {
            f = mixer->next();
        } catch (const std::exception &e) {
            std::fprintf(stderr, "preview audio: %s\n", e.what());
            break;
        }
        const int n = f->nb_samples;
        const float vol = monitor_volume_;
        buf.assign(reinterpret_cast<const float *>(f->data[0]), reinterpret_cast<const float *>(f->data[0]) + 2 * n);
        if (vol < 0.999f)
            for (auto &s : buf)
                s *= vol;
        meters_[0] = mixer->peak(0) * vol;
        meters_[1] = mixer->peak(1) * vol;
        loudness_.feed(f.get());  // the mix, before the monitor volume
        if (device && !out.write(buf.data(), n)) {
            device = false;
            sound_ok_ = false;
        }
        written += n;
        std::int64_t played;
        if (device) {
            played = std::max<std::int64_t>(0, out.played() - base_written);
        } else {
            // No sound card: pace by the wall clock.
            const std::int64_t due = wall0 + av_rescale(written, kSecond, AudioMixer::kRate);
            const std::int64_t wait = due - now_us() - 20000;
            if (wait > 0)
                std::this_thread::sleep_for(std::chrono::microseconds(wait));
            played = std::min(written, av_rescale(now_us() - wall0, AudioMixer::kRate, kSecond));
        }
        if (audio_seek_)
            continue;  // a newer place is waiting; don't report the old one
        audio_clock_ = start + av_rescale(played, kSecond, AudioMixer::kRate);
        audio_clock_wall_ = now_us();
        if (debug && (written / n) % 47 == 0)
            std::fprintf(stderr, "audio: wall %.2f written %.2f played %.2f\n", (now_us() - wall0) / 1e6,
                         double(written) / AudioMixer::kRate, double(played) / AudioMixer::kRate);
        if (start + av_rescale(written, kSecond, AudioMixer::kRate) > duration + kSecond / 4 && !audio_seek_)
            break;
    }
    // The stream stays open for the next play.
    meters_[0] = meters_[1] = 0.f;
    audio_running_ = false;
}

void PreviewEngine::shuttle_run(Micros start, double speed) {
    Project snap;
    {
        std::lock_guard<std::mutex> lock(project_mutex_);
        snap = project_;
    }
    std::unique_ptr<AudioMixer> mixer;
    std::unique_ptr<ShuttleAudio> sh;
    try {
        mixer = std::make_unique<AudioMixer>(snap, AV_SAMPLE_FMT_FLT, 1024);
        const std::int64_t len = av_rescale(std::max<Micros>(0, snap.duration()), AudioMixer::kRate, kSecond);
        sh = std::make_unique<ShuttleAudio>(*mixer, len);
        sh->start(double(av_rescale(start, AudioMixer::kRate, kSecond)), speed);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "preview shuttle: %s\n", e.what());
        audio_running_ = false;
        shuttle_audio_ = false;
        return;
    }
    if (warm_thread_.joinable())
        warm_thread_.join();
    AudioOutput &out = out_;
    bool device = out.is_open() && !out_failed_;
    if (!device && !out_failed_) {
        std::string err;
        device = out.open(&err);
        if (!device) {
            out_failed_ = true;
            std::lock_guard<std::mutex> lock(error_mutex_);
            sound_error_ = err;
        }
    }
    sound_ok_ = device;
    std::int64_t base_written = out.written();
    const Micros duration = snap.duration();
    std::int64_t wall0 = now_us();
    std::int64_t written = 0;
    std::vector<float> buf(2048, 0.f);
    const int block = 1024;
    while (!audio_stop_) {
        {
            std::lock_guard<std::mutex> lock(project_mutex_);
            if (project_.revision() != snap.revision()) {
                snap = project_;
                mixer->project_changed();
                sh->invalidate();
            }
        }
        if (audio_seek_.exchange(false)) {
            start = audio_seek_to_;
            sh->start(double(av_rescale(start, AudioMixer::kRate, kSecond)), speed);
            base_written = out.written();
            wall0 = now_us();
            written = 0;
            audio_clock_ = start;
        }
        sh->render(buf.data(), block);
        const float vol = monitor_volume_;
        if (vol < 0.999f)
            for (int i = 0; i < block * 2; ++i)
                buf[std::size_t(i)] *= vol;
        float pk0 = 0, pk1 = 0;
        for (int i = 0; i < block; ++i) {
            pk0 = std::max(pk0, std::fabs(buf[std::size_t(2 * i)]));
            pk1 = std::max(pk1, std::fabs(buf[std::size_t(2 * i + 1)]));
        }
        meters_[0] = pk0 * vol;
        meters_[1] = pk1 * vol;
        if (device && !out.write(buf.data(), block)) {
            device = false;
            sound_ok_ = false;
        }
        written += block;
        std::int64_t played;
        if (device) {
            played = std::max<std::int64_t>(0, out.played() - base_written);
        } else {
            const std::int64_t due = wall0 + av_rescale(written, kSecond, AudioMixer::kRate);
            const std::int64_t wait = due - now_us() - 20000;
            if (wait > 0)
                std::this_thread::sleep_for(std::chrono::microseconds(wait));
            played = std::min(written, av_rescale(now_us() - wall0, AudioMixer::kRate, kSecond));
        }
        if (audio_seek_)
            continue;
        audio_clock_ = start + Micros(std::llround(double(av_rescale(played, kSecond, AudioMixer::kRate)) * speed));
        audio_clock_wall_ = now_us();
        if (sh->ended())
            break;
        if (speed > 0 && audio_clock_ > duration + kSecond / 4)
            break;
        if (speed < 0 && audio_clock_ < -kSecond / 4)
            break;
    }
    meters_[0] = meters_[1] = 0.f;
    audio_running_ = false;
    shuttle_audio_ = false;
}

void PreviewEngine::run() {
    std::deque<Clock::time_point> recent;
    Clock::time_point play_wall{};
    Micros play_base = 0;
    std::int64_t last_frame = INT64_MIN;
    std::uint64_t session = 0;
    // Item 10: a drag (seeks close together) is answered with keyframes
    // first; the exact frame follows once the playhead rests.
    const char *nokey = std::getenv("LVE_NO_KEY_SCRUB");
    const bool key_scrub = !(nokey && *nokey == '1');
    Clock::time_point last_seek{};
    bool refine = false;
    Micros refine_t = 0;
    std::uint64_t refine_sid = 0;
    Clock::time_point refine_since{}, refine_req{};

    for (;;) {
        bool do_seek = false, do_dirty = false, rebuild = false, compare;
        double split = 0.5;
        Micros target = 0;
        std::uint64_t sid = 0;
        Clock::time_point stime{};
        double scale;
        std::function<std::string(const std::string &)> proxy_for;
        std::function<std::string(const std::string &, const ConformPlan &)> conform_proxy_for;
        std::uint64_t cur_session;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // Paused: sleep until a seek or a project change. A 200 ms poll
            // woke the worker (and the GL thread) while the window sat idle.
            if (playing_)
                cv_.wait_for(lock, std::chrono::milliseconds(2),
                             [&] { return quit_ || seek_pending_ || dirty_ || playing_; });
            else if (refine)
                cv_.wait_for(lock, std::chrono::milliseconds(30),
                             [&] { return quit_ || seek_pending_ || dirty_ || playing_; });
            else
                cv_.wait(lock, [&] { return quit_ || seek_pending_ || dirty_ || playing_ || rebuild_; });
            if (quit_)
                return;
            rebuild = rebuild_;
            rebuild_ = false;
            scale = scale_;
            proxy_for = proxy_for_;
            conform_proxy_for = conform_proxy_for_;
            compare = compare_;
            split = compare_split_;
            if (seek_pending_) {
                do_seek = true;
                seek_pending_ = false;
                target = seek_target_;
                sid = seek_id_;
                stime = seek_time_;
            }
            do_dirty = dirty_;
            dirty_ = false;
            cur_session = play_session_;
        }

        {
            std::lock_guard<std::mutex> plock(project_mutex_);
            if (!comp_ || project_.revision() != snapshot_.revision())
                History::assign_sharing(snapshot_, project_);
        }
        // 10-bit projects preview in 10 bits at Full quality (FW4); below
        // Full the preview is a draft and stays 8-bit.
        const int depth = scale >= 0.99 && snapshot_.precision > 8 ? 10 : 8;
        if (depth != comp_depth_ || snapshot_.output_lut != comp_lut_)
            rebuild = true;
        // The compositor caches the canvas size from the project it was built
        // with. The first imported clip can resize the project, and a stale
        // canvas leaves the picture small while the selection handles follow
        // the new frame.
        if (snapshot_.width != comp_w_ || snapshot_.height != comp_h_)
            rebuild = true;
        if (rebuild || !comp_) {
            ++rebuilds_;
            comp_depth_ = depth;
            comp_lut_ = snapshot_.output_lut;
            CompositorOptions co;
            co.scale = scale;
            co.depth = depth;
            co.output_lut = snapshot_.output_lut;
            // Round 4: preview keeps YUV and lets GtkGLArea convert, unless
            // Before/After needs two RGBA pictures for the split shader.
            co.out_format = (!compare && std::getenv("LVE_PREVIEW_RGBA") == nullptr) ? AV_PIX_FMT_YUV420P
                                                                                    : AV_PIX_FMT_RGBA;
            co.fast_scaling = true;
            co.preview = true;
            co.gpu_grade = true;
            co.slice_threads = true;
            co.draft_decode = scale < 0.99;  // item 12: Half and Quarter
            co.shared_cache = true;
            co.frame_cache_mb = 0;
            SharedFrameCache::preview().set_preview_size(int(std::lround(snapshot_.width * scale)),
                                                         int(std::lround(snapshot_.height * scale)));
            // Proxies at any quality when switched on (PF1); export never
            // uses them.
            if (use_proxies_) {
                co.proxy_for = proxy_for;
                co.conform_proxy_for = conform_proxy_for;
            }
            comp_ = std::make_unique<Compositor>(snapshot_, co);
            co.effects = false;
            before_ = std::make_unique<Compositor>(snapshot_, co);
            comp_w_ = snapshot_.width;
            comp_h_ = snapshot_.height;
        }
        const Micros duration = snapshot_.duration();
        const Micros frame_us = std::max<Micros>(1, snapshot_.frame_time(1));
        const double speed = speed_;

        Micros t;
        PreviewFrame out;
        bool stop_now = false;
        bool keyframes = false;
        if (do_seek) {
            t = std::min(target, std::max<Micros>(0, duration - frame_us));
            keyframes = key_scrub && !playing_ && last_seek != Clock::time_point{} && stime - last_seek < std::chrono::milliseconds(250);
            last_seek = stime;
            refine = keyframes;
            refine_t = t;
            refine_sid = sid;
            refine_since = Clock::now();
            refine_req = stime;
            out.seek_id = sid;
            out.seek_requested = stime;
            play_wall = Clock::now();
            play_base = t;
            session = cur_session;
            last_frame = INT64_MIN;
        } else if (playing_) {
            if (session != cur_session) {
                session = cur_session;
                play_wall = Clock::now();
                play_base = position_;
                last_frame = INT64_MIN;
            }
            std::int64_t k;
            if (uncapped_) {
                k = last_frame == INT64_MIN ? preview_frame_at(snapshot_, play_base) : last_frame + 1;
            } else {
                Micros now;
                if (audio_running_ && audio_clock_wall_ != 0) {
                    // The sound card's clock, smoothed between its updates.
                    now = audio_clock_ + std::min<std::int64_t>(40000, now_us() - audio_clock_wall_);
                } else if (audio_running_ && std::chrono::duration<double>(Clock::now() - play_wall).count() < 1.5) {
                    // Sound is starting: hold the first frame until it plays
                    // (the picture follows the sound, never runs ahead of it).
                    now = play_base;
                } else {
                    const double el = std::chrono::duration<double, std::micro>(Clock::now() - play_wall).count();
                    now = play_base + Micros(el * speed);
                }
                k = preview_frame_at(snapshot_, now);
                if (k == last_frame) {
                    // Too early for the next frame: wait for it, or for a seek.
                    const Micros wait =
                        std::max<Micros>(500, speed > 0 ? preview_frame_time(snapshot_, k + 1) - now : 2000);
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait_for(lock, std::chrono::microseconds(std::min<Micros>(wait, 20000)),
                                 [&] { return quit_ || seek_pending_ || dirty_ || rebuild_; });
                    continue;
                }
                if (last_frame != INT64_MIN && std::llabs(k - last_frame) > 1) {
                    std::lock_guard<std::mutex> lock(frame_mutex_);
                    stats_.skipped += std::llabs(k - last_frame) - 1;
                }
            }
            t = preview_frame_time(snapshot_, k);
            if (t >= duration) {
                if (uncapped_) {
                    // Loop, so a benchmark can run longer than the project.
                    t = 0;
                    play_wall = Clock::now();
                    play_base = 0;
                    last_frame = INT64_MIN;
                } else {
                    t = std::max<Micros>(0, duration - frame_us);
                    stop_now = true;
                }
            } else if (t < 0) {
                t = 0;
                stop_now = true;
            }
        } else if (do_dirty) {
            t = position_;
            refine = false;
        } else if (refine && !playing_ && Clock::now() - refine_since >= std::chrono::milliseconds(80)) {
            // The playhead rests: the exact frame for the last seek.
            t = refine_t;
            out.seek_id = refine_sid;
            out.seek_requested = refine_req;
            refine = false;
        } else {
            if (playing_)
                refine = false;
            continue;
        }

        const auto r0 = Clock::now();
        try {
            comp_->set_keyframe_scrub(keyframes);
            out.frame = comp_->render(t);
            out.lut = comp_->preview_lut();
            out.mixed_grade = comp_->mixed_gpu_grade();
            if (out.mixed_grade) {
                out.lut_b = comp_->preview_lut_b();
                out.lut_post = comp_->preview_lut_post();
                out.layer_a = comp_->preview_layer_a();
                out.layer_b = comp_->preview_layer_b();
                out.alpha_a = comp_->preview_alpha_a();
                out.alpha_b = comp_->preview_alpha_b();
                out.mix = comp_->preview_mix();
            }
            comp_->set_keyframe_scrub(false);
            if (compare && !playing_ && out.frame) {
                FramePtr b = before_->render(t);
                if (b && b->width == out.frame->width && b->height == out.frame->height) {
                    // Round 2: hand both pictures to the preview widget; the
                    // split is drawn in the GL shader (CPU fallback in the panel).
                    out.before = std::move(b);
                    out.compare = true;
                    out.compare_split = split;
                }
            }
        } catch (const std::exception &e) {
            std::fprintf(stderr, "preview: %s\n", e.what());
            continue;
        }
        const auto r1 = Clock::now();
        out.render_ms = std::chrono::duration<double, std::milli>(r1 - r0).count();
        out.time = t;
        if (do_seek) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (seek_pending_ && seek_id_ != sid) {
                // A newer scrub target arrived while this frame decoded.
                continue;
            }
        }
        position_ = t;
        // Open the next clip before its cut (review-1 P4). Not in the
        // uncapped bench mode, which measures raw rendering.
        if (playing_ && speed != 0 && !stop_now && !uncapped_) {
            comp_->set_reverse(speed < 0);
            comp_->preroll(t, kSecond + kSecond / 2);
        }
        last_frame = preview_frame_at(snapshot_, t);
        if (stop_now) {
            playing_ = false;
            ended_ = true;
        }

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
