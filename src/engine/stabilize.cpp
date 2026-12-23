// SPDX-License-Identifier: GPL-3.0-or-later

#include "stabilize.hpp"

#include "analyzer.hpp"
#include "av.hpp"
#include "conform.hpp"
#include "effects.hpp"
#include "media.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace lve {

namespace {

std::string escape_filter_path(const std::string &p) {
    std::string o;
    for (char c : p) {
        if (c == '\\' || c == ':' || c == '\'' || c == '[' || c == ']' || c == ',')
            o += '\\';
        o += c;
    }
    return o;
}

bool clip_wants_stabilize(const Clip &c) {
    const Effect *e = c.effect("stabilize");
    return e && e->enabled && effect_value(*e, "strength") >= 1.0 && c.kind == ClipKind::Media && !c.path.empty();
}

bool clip_wants_flow(const Clip &c) {
    return c.kind == ClipKind::Media && c.interp.motion == 2 && !c.path.empty();
}

struct Job {
    std::string key;
    std::string path;
    std::string name;
    Micros from = 0;
    Micros to = 0;
    std::string trf;
};

struct Hub {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Job> queue;
    std::map<std::string, std::string> ready;     // key -> trf
    std::map<std::string, bool> disk_known;       // key -> exists
    std::map<std::string, HeavyCache> heavy;      // key -> state
    std::map<std::string, bool> conform_ready;    // file -> ready
    std::set<std::string> running_keys;
    std::set<std::string> cancel_keys;
    std::string current;
    std::string current_key;
    std::string current_path;
    double progress_ = 0;
    std::function<void(const std::string &)> notify;
    bool quit = false;
    std::thread worker;
    int jobs_started = 0;
    Micros last_from = 0, last_to = 0;
    std::atomic<bool> stop_current{false};

    Hub() { worker = std::thread([this] { run(); }); }
    ~Hub() {
        {
            std::lock_guard<std::mutex> lock(mu);
            quit = true;
            stop_current = true;
        }
        cv.notify_all();
        if (worker.joinable())
            worker.join();
    }

    void run();
    bool write_trf(const Job &job, const std::function<bool(double)> &progress, const std::atomic<bool> *stop);
};

Hub &hub() {
    static Hub h;
    return h;
}

std::string media_stamp(const std::string &media) {
    struct stat st {};
    long long mtime = 0, size = 0;
    if (stat(media.c_str(), &st) == 0) {
        mtime = (long long)st.st_mtime;
        size = (long long)st.st_size;
    }
    return media + "|" + std::to_string(mtime) + "|" + std::to_string(size);
}

void range_of(const Clip &c, Micros &from, Micros &to) {
    from = std::max<Micros>(0, c.in - kStabilizePad);
    Micros end = c.out + kStabilizePad;
    if (c.source_length > 0)
        end = std::min(end, c.source_length);
    to = std::max(from + kSecond / 10, end);
}

}  // namespace

std::string stabilize_key(const Clip &c) {
    Micros from = 0, to = 0;
    range_of(c, from, to);
    const Effect *e = c.effect("stabilize");
    const int strength = e ? int(std::lround(effect_value(*e, "strength"))) : 0;
    return media_stamp(c.path) + "|" + std::to_string((long long)from) + "|" + std::to_string((long long)to) +
           "|s" + std::to_string(strength);
}

std::string stabilize_trf_path(const Clip &c) {
    const std::string key = stabilize_key(c);
    gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, key.c_str(), -1);
    const std::string dir = cache_dir("stab");
    std::string out = dir + "/" + (sum ? sum : "x") + ".trf";
    g_free(sum);
    return out;
}

bool Hub::write_trf(const Job &job, const std::function<bool(double)> &progress, const std::atomic<bool> *stop) {
    if (g_file_test(job.trf.c_str(), G_FILE_TEST_EXISTS))
        return true;
    if (!filter_available("vidstabdetect"))
        return false;
    const std::string tmp = job.trf + ".part";
    g_unlink(tmp.c_str());
    try {
        VideoSource src(job.path);
        AVFilterGraph *g = avfilter_graph_alloc();
        char buf[768];
        std::snprintf(buf, sizeof buf,
                      "buffer@in=video_size=%dx%d:pix_fmt=%d:time_base=1/30:pixel_aspect=1/1,"
                      "vidstabdetect=result=%s:shakiness=6:accuracy=8,buffersink@out",
                      src.width(), src.height(), int(src.pix_fmt()), escape_filter_path(tmp).c_str());
        AVFilterInOut *ins = nullptr, *outs = nullptr;
        int ret = avfilter_graph_parse_ptr(g, buf, &ins, &outs, nullptr);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        if (ret >= 0)
            ret = avfilter_graph_config(g, nullptr);
        if (ret < 0) {
            avfilter_graph_free(&g);
            g_unlink(tmp.c_str());
            return false;
        }
        AVFilterContext *in = avfilter_graph_get_filter(g, "buffer@in");
        AVFilterContext *out = avfilter_graph_get_filter(g, "buffersink@out");
        const Micros dur = std::max<Micros>(src.duration(), kSecond / 10);
        const Micros from = std::clamp(job.from, Micros(0), dur);
        const Micros to = std::clamp(job.to, from + kSecond / 30, dur + kSecond / 10);
        const Micros step = kSecond / 15;
        FramePtr got = make_frame();
        const Micros span = std::max<Micros>(1, to - from);
        bool cancelled = false;
        for (Micros t = from; t < to; t += step) {
            if ((stop && stop->load()) || stop_current.load()) {
                cancelled = true;
                break;
            }
            const AVFrame *f = src.frame_at(t);
            if (!f)
                break;
            FramePtr copy = ref_frame(f);
            copy->pts = av_rescale(t, 30, kSecond);
            if (av_buffersrc_add_frame_flags(in, copy.get(), 0) < 0)
                break;
            while (av_buffersink_get_frame(out, got.get()) >= 0)
                av_frame_unref(got.get());
            const double p = std::clamp(double(t - from) / double(span), 0.0, 0.99);
            {
                std::lock_guard<std::mutex> lock(mu);
                if (current_key == job.key)
                    progress_ = p;
            }
            if (progress && !progress(p)) {
                cancelled = true;
                break;
            }
        }
        if (!cancelled && av_buffersrc_add_frame_flags(in, nullptr, 0) < 0) {
            avfilter_graph_free(&g);
            g_unlink(tmp.c_str());
            return false;
        }
        while (av_buffersink_get_frame(out, got.get()) >= 0)
            av_frame_unref(got.get());
        avfilter_graph_free(&g);
        if (cancelled) {
            g_unlink(tmp.c_str());
            return false;
        }
        if (!g_file_test(tmp.c_str(), G_FILE_TEST_EXISTS))
            return false;
        if (g_rename(tmp.c_str(), job.trf.c_str()) != 0) {
            g_unlink(tmp.c_str());
            return g_file_test(job.trf.c_str(), G_FILE_TEST_EXISTS);
        }
        return true;
    } catch (...) {
        g_unlink(tmp.c_str());
        return false;
    }
}

void Hub::run() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [&] { return quit || !queue.empty(); });
            if (quit)
                return;
            job = queue.front();
            queue.pop_front();
            if (cancel_keys.count(job.key)) {
                cancel_keys.erase(job.key);
                heavy[job.key] = HeavyCache::Missing;
                continue;
            }
            running_keys.insert(job.key);
            current_key = job.key;
            current_path = job.path;
            current = job.name.empty() ? job.path : job.name;
            progress_ = 0;
            stop_current = false;
            heavy[job.key] = HeavyCache::Running;
            ++jobs_started;
            last_from = job.from;
            last_to = job.to;
        }
        const bool ok = write_trf(job, {}, nullptr);
        std::function<void(const std::string &)> fn;
        {
            std::lock_guard<std::mutex> lock(mu);
            running_keys.erase(job.key);
            current_key.clear();
            current_path.clear();
            current.clear();
            progress_ = ok ? 1.0 : 0.0;
            cancel_keys.erase(job.key);
            if (ok) {
                ready[job.key] = job.trf;
                disk_known[job.key] = true;
                heavy[job.key] = HeavyCache::Ready;
            } else {
                heavy[job.key] = HeavyCache::Missing;
            }
            fn = notify;
        }
        cv.notify_all();
        if (ok && fn)
            fn(job.path);
    }
}

bool stabilize_ready(const Clip &c) {
    if (!clip_wants_stabilize(c))
        return false;
    const std::string key = stabilize_key(c);
    const std::string trf = stabilize_trf_path(c);
    // Readiness follows the file on disk: a cached hit is not enough after
    // the .trf is deleted.
    const bool exists = g_file_test(trf.c_str(), G_FILE_TEST_EXISTS);
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.disk_known[key] = exists;
    if (exists) {
        h.ready[key] = trf;
        h.heavy[key] = HeavyCache::Ready;
        return true;
    }
    h.ready.erase(key);
    if (h.heavy[key] == HeavyCache::Ready)
        h.heavy[key] = HeavyCache::Missing;
    return false;
}

void stabilize_request(const Clip &c) {
    if (!clip_wants_stabilize(c) || !filter_available("vidstabdetect"))
        return;
    if (stabilize_ready(c))
        return;
    Job job;
    job.key = stabilize_key(c);
    job.path = c.path;
    job.name = c.name.empty() ? c.path : c.name;
    range_of(c, job.from, job.to);
    job.trf = stabilize_trf_path(c);
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    if (h.ready.count(job.key) || h.running_keys.count(job.key))
        return;
    for (const auto &q : h.queue)
        if (q.key == job.key)
            return;
    h.queue.push_back(job);
    h.heavy[job.key] = HeavyCache::Running;
    h.cv.notify_all();
}

bool stabilize_ensure(const Clip &c, const std::function<bool(double)> &progress, const std::atomic<bool> *stop) {
    if (!clip_wants_stabilize(c))
        return true;
    if (stabilize_ready(c))
        return true;
    Job job;
    job.key = stabilize_key(c);
    job.path = c.path;
    job.name = c.name;
    range_of(c, job.from, job.to);
    job.trf = stabilize_trf_path(c);
    Hub &h = hub();
    auto queued_or_running = [&] {
        return h.running_keys.count(job.key) ||
               std::any_of(h.queue.begin(), h.queue.end(), [&](const Job &q) { return q.key == job.key; });
    };
    {
        std::unique_lock<std::mutex> lock(h.mu);
        // One writer per key: wait for a background job, otherwise claim it
        // so stabilize_request cannot start a second write of the same .trf.
        for (;;) {
            if (stop && stop->load())
                return false;
            if (g_file_test(job.trf.c_str(), G_FILE_TEST_EXISTS)) {
                h.ready[job.key] = job.trf;
                h.disk_known[job.key] = true;
                h.heavy[job.key] = HeavyCache::Ready;
                return true;
            }
            if (!queued_or_running())
                break;
            h.cv.wait_for(lock, std::chrono::milliseconds(50));
            if (h.quit)
                return false;
        }
        h.running_keys.insert(job.key);
        h.last_from = job.from;
        h.last_to = job.to;
        ++h.jobs_started;
        h.heavy[job.key] = HeavyCache::Running;
        h.current_key = job.key;
        h.current = job.name.empty() ? job.path : job.name;
        h.current_path = job.path;
    }
    const bool ok = h.write_trf(job, progress, stop);
    {
        std::lock_guard<std::mutex> lock(h.mu);
        h.running_keys.erase(job.key);
        if (h.current_key == job.key) {
            h.current_key.clear();
            h.current.clear();
            h.current_path.clear();
        }
        if (ok) {
            h.ready[job.key] = job.trf;
            h.disk_known[job.key] = true;
            h.heavy[job.key] = HeavyCache::Ready;
        } else {
            h.heavy[job.key] = HeavyCache::Missing;
        }
    }
    h.cv.notify_all();
    return ok;
}

void stabilize_cancel_path(const std::string &path) {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.queue.erase(std::remove_if(h.queue.begin(), h.queue.end(),
                                 [&](const Job &j) {
                                     if (j.path != path)
                                         return false;
                                     h.cancel_keys.insert(j.key);
                                     h.heavy[j.key] = HeavyCache::Missing;
                                     return true;
                                 }),
                  h.queue.end());
    if (!h.current_path.empty() && h.current_path == path) {
        h.stop_current = true;
        h.cancel_keys.insert(h.current_key);
    }
}

void stabilize_cancel_all() {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    for (const auto &j : h.queue)
        h.cancel_keys.insert(j.key);
    h.queue.clear();
    h.stop_current = true;
    if (!h.current_key.empty())
        h.cancel_keys.insert(h.current_key);
}

void stabilize_sync_project(const Project &p) {
    std::set<std::string> keep;
    for (const auto &tr : p.tracks)
        for (const auto &c : tr.clips)
            if (clip_wants_stabilize(c))
                keep.insert(stabilize_key(c));
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.queue.erase(std::remove_if(h.queue.begin(), h.queue.end(),
                                 [&](const Job &j) {
                                     if (keep.count(j.key))
                                         return false;
                                     h.cancel_keys.insert(j.key);
                                     return true;
                                 }),
                  h.queue.end());
    if (!h.current_key.empty() && !keep.count(h.current_key)) {
        h.stop_current = true;
        h.cancel_keys.insert(h.current_key);
    }
}

void stabilize_set_notify(std::function<void(const std::string &path)> fn) {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.notify = std::move(fn);
}

StabilizeStatus stabilize_status() {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    StabilizeStatus s;
    s.queued = int(h.queue.size()) + (h.current_key.empty() ? 0 : 1);
    s.current = h.current;
    s.progress = h.progress_;
    s.running = !h.current_key.empty() || !h.queue.empty();
    return s;
}

void note_conform_ready(const std::string &file, bool ready) {
    if (file.empty())
        return;
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.conform_ready[file] = ready;
}

HeavyCache clip_heavy_cache(const Clip &c, double project_fps) {
    Hub &h = hub();
    if (clip_wants_stabilize(c)) {
        const std::string key = stabilize_key(c);
        {
            std::lock_guard<std::mutex> lock(h.mu);
            if (h.running_keys.count(key))
                return HeavyCache::Running;
            for (const auto &q : h.queue)
                if (q.key == key)
                    return HeavyCache::Running;
        }
        return stabilize_ready(c) ? HeavyCache::Ready : HeavyCache::Missing;
    }
    if (clip_wants_flow(c)) {
        if (flow_ready(c, project_fps))
            return HeavyCache::Ready;
        return flow_running(c) ? HeavyCache::Running : HeavyCache::Missing;
    }
    return HeavyCache::None;
}

double clip_heavy_progress(const Clip &c, double project_fps) {
    if (clip_wants_flow(c)) {
        if (flow_ready(c, project_fps))
            return 1;
        return flow_status().progress;
    }
    if (!clip_wants_stabilize(c))
        return 0;
    const std::string key = stabilize_key(c);
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    if (h.current_key == key)
        return h.progress_;
    if (h.ready.count(key))
        return 1;
    return 0;
}

int stabilize_jobs_started() {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    return h.jobs_started;
}

Micros stabilize_last_from() {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    return h.last_from;
}

Micros stabilize_last_to() {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    return h.last_to;
}

void stabilize_reset_counters() {
    Hub &h = hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.jobs_started = 0;
    h.last_from = h.last_to = 0;
}

bool stabilize_wait_idle(int timeout_ms) {
    Hub &h = hub();
    std::unique_lock<std::mutex> lock(h.mu);
    return h.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [&] { return h.queue.empty() && h.running_keys.empty(); });
}

namespace {

struct FlowJob {
    std::string key;
    std::string path;
    std::string name;
    ConformPlan plan;
};

struct FlowHub {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<FlowJob> queue;
    std::map<std::string, bool> ready;
    std::map<std::string, std::string> clip_key;  // path|in|out -> cache file
    std::set<std::string> running;
    std::set<std::string> cancel;
    std::string current;
    std::string current_key;
    std::string current_path;
    double progress_ = 0;
    std::function<void(const std::string &)> notify;
    bool quit = false;
    std::atomic<bool> stop_current{false};
    std::thread worker;
    double last_fps = 30;

    FlowHub() { worker = std::thread([this] { run(); }); }
    ~FlowHub() {
        {
            std::lock_guard<std::mutex> lock(mu);
            quit = true;
            stop_current = true;
        }
        cv.notify_all();
        if (worker.joinable())
            worker.join();
    }
    void run();
};

FlowHub &flow_hub() {
    static FlowHub h;
    return h;
}

std::string flow_clip_id(const Clip &c, double project_fps) {
    const double pf = project_fps > 1 ? project_fps : flow_hub().last_fps;
    char fps[32];
    std::snprintf(fps, sizeof fps, "%.6f", pf);
    return c.path + "|flow|" + std::to_string(c.in) + "|" + std::to_string(c.out) + "|" +
           std::to_string(c.interp.motion) + "|" + std::to_string(c.speed) + "|" + fps + "|" +
           std::to_string(c.interp.field) + "|" + std::to_string(c.hold);
}

bool plan_for_clip(const Clip &c, double project_fps, ConformPlan &plan) {
    int order = 0;
    double fps = 0;
    try {
        VideoSource probe(c.path);
        order = probe.field_order();
        const AVRational fr = probe.frame_rate();
        fps = fr.num > 0 ? av_q2d(fr) : 0;
    } catch (const std::exception &) {
        return false;
    }
    const double pf = project_fps > 1 ? project_fps : flow_hub().last_fps;
    plan = conform_plan(c, order, fps, pf);
    return !plan.cache.empty();
}

void FlowHub::run() {
    for (;;) {
        FlowJob job;
        {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [&] { return quit || !queue.empty(); });
            if (quit)
                return;
            job = queue.front();
            queue.pop_front();
            running.insert(job.key);
            current = job.name;
            current_key = job.key;
            current_path = job.path;
            progress_ = 0;
            stop_current = false;
        }
        std::string err;
        const bool ok = render_conform_cache(
            job.path, job.plan,
            [this](double f) {
                std::lock_guard<std::mutex> lock(mu);
                progress_ = f;
            },
            &stop_current, &err);
        std::function<void(const std::string &)> note;
        {
            std::lock_guard<std::mutex> lock(mu);
            running.erase(job.key);
            current.clear();
            current_key.clear();
            current_path.clear();
            if (ok) {
                ready[job.key] = true;
                note_conform_ready(job.key, true);
            }
            note = notify;
        }
        cv.notify_all();
        if (note)
            note(job.path);
        (void)err;
    }
}

}  // namespace

void flow_request(const Clip &c, double project_fps) {
    if (!clip_wants_flow(c))
        return;
    ConformPlan plan;
    if (!plan_for_clip(c, project_fps, plan))
        return;
    if (g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS)) {
        FlowHub &h = flow_hub();
        std::lock_guard<std::mutex> lock(h.mu);
        h.ready[plan.cache] = true;
        h.clip_key[flow_clip_id(c, project_fps)] = plan.cache;
        if (project_fps > 1)
            h.last_fps = project_fps;
        note_conform_ready(plan.cache, true);
        return;
    }
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    if (project_fps > 1)
        h.last_fps = project_fps;
    h.clip_key[flow_clip_id(c, project_fps)] = plan.cache;
    if (h.ready[plan.cache] || h.running.count(plan.cache))
        return;
    for (const auto &q : h.queue)
        if (q.key == plan.cache)
            return;
    FlowJob job;
    job.key = plan.cache;
    job.path = c.path;
    job.name = c.name.empty() ? c.path : c.name;
    job.plan = plan;
    h.queue.push_back(job);
    h.cv.notify_all();
}

bool flow_ready(const Clip &c, double project_fps) {
    if (!clip_wants_flow(c))
        return true;
    FlowHub &h = flow_hub();
    const std::string id = flow_clip_id(c, project_fps);
    {
        std::lock_guard<std::mutex> lock(h.mu);
        auto it = h.clip_key.find(id);
        if (it != h.clip_key.end()) {
            const bool exists = g_file_test(it->second.c_str(), G_FILE_TEST_EXISTS);
            h.ready[it->second] = exists;
            return exists;
        }
    }
    ConformPlan plan;
    if (!plan_for_clip(c, project_fps, plan))
        return false;
    const bool exists = g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS);
    std::lock_guard<std::mutex> lock(h.mu);
    h.clip_key[id] = plan.cache;
    if (exists)
        h.ready[plan.cache] = true;
    return exists;
}

bool flow_ensure(const Clip &c, double project_fps, const std::function<bool(double)> &progress,
                 const std::atomic<bool> *stop) {
    if (!clip_wants_flow(c))
        return true;
    if (flow_ready(c, project_fps))
        return true;
    flow_request(c, project_fps);
    ConformPlan plan;
    if (!plan_for_clip(c, project_fps, plan))
        return false;
    FlowHub &h = flow_hub();
    for (;;) {
        if ((stop && stop->load()) || (progress && !progress(flow_status().progress)))
            return false;
        if (g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS) || flow_ready(c, project_fps))
            return true;
        std::unique_lock<std::mutex> lock(h.mu);
        const bool queued = h.running.count(plan.cache) ||
                            std::any_of(h.queue.begin(), h.queue.end(), [&](const FlowJob &j) { return j.key == plan.cache; });
        if (!queued) {
            // Claim the key before writing on this thread so a concurrent
            // flow_request cannot start a second .partial.mov writer.
            h.running.insert(plan.cache);
            h.current_key = plan.cache;
            h.current_path = c.path;
            h.current = c.name.empty() ? c.path : c.name;
            break;
        }
        h.cv.wait_for(lock, std::chrono::milliseconds(50));
        if (h.quit)
            return false;
    }
    if (g_file_test(plan.cache.c_str(), G_FILE_TEST_EXISTS)) {
        std::lock_guard<std::mutex> lock(h.mu);
        h.running.erase(plan.cache);
        if (h.current_key == plan.cache) {
            h.current_key.clear();
            h.current_path.clear();
            h.current.clear();
        }
        h.ready[plan.cache] = true;
        note_conform_ready(plan.cache, true);
        h.cv.notify_all();
        return true;
    }
    std::string err;
    std::atomic<bool> local_stop{false};
    const bool ok = render_conform_cache(
        c.path, plan,
        [&](double f) {
            if (progress && !progress(f))
                local_stop = true;
        },
        stop ? stop : &local_stop, &err);
    {
        std::lock_guard<std::mutex> lock(h.mu);
        h.running.erase(plan.cache);
        if (h.current_key == plan.cache) {
            h.current_key.clear();
            h.current_path.clear();
            h.current.clear();
        }
        if (ok) {
            h.ready[plan.cache] = true;
            note_conform_ready(plan.cache, true);
        }
    }
    h.cv.notify_all();
    return ok;
}

void flow_cancel_path(const std::string &path) {
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.queue.erase(std::remove_if(h.queue.begin(), h.queue.end(), [&](const FlowJob &j) { return j.path == path; }),
                  h.queue.end());
    if (!h.current_path.empty() && h.current_path == path)
        h.stop_current = true;
}

void flow_cancel_all() {
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.queue.clear();
    h.stop_current = true;
}

void flow_sync_project(const Project &p) {
    std::set<std::string> keep;
    for (const auto &tr : p.tracks)
        for (const auto &c : tr.clips)
            if (clip_wants_flow(c)) {
                keep.insert(c.path);
                flow_request(c, p.fps());
            }
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.queue.erase(std::remove_if(h.queue.begin(), h.queue.end(), [&](const FlowJob &j) { return !keep.count(j.path); }),
                  h.queue.end());
    if (!h.current_path.empty() && !keep.count(h.current_path))
        h.stop_current = true;
}

void flow_set_notify(std::function<void(const std::string &path)> fn) {
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    h.notify = std::move(fn);
}

bool flow_running(const Clip &c) {
    if (!clip_wants_flow(c))
        return false;
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    auto it = h.clip_key.find(flow_clip_id(c, h.last_fps));
    if (it == h.clip_key.end())
        return !h.current_key.empty() || !h.queue.empty();
    if (h.running.count(it->second))
        return true;
    for (const auto &q : h.queue)
        if (q.key == it->second)
            return true;
    return false;
}

StabilizeStatus flow_status() {
    FlowHub &h = flow_hub();
    std::lock_guard<std::mutex> lock(h.mu);
    StabilizeStatus s;
    s.queued = int(h.queue.size()) + (h.current_key.empty() ? 0 : 1);
    s.current = h.current;
    s.progress = h.progress_;
    s.running = !h.current_key.empty() || !h.queue.empty();
    return s;
}

bool flow_wait_idle(int timeout_ms) {
    FlowHub &h = flow_hub();
    std::unique_lock<std::mutex> lock(h.mu);
    return h.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [&] { return h.queue.empty() && h.running.empty(); });
}

}  // namespace lve
