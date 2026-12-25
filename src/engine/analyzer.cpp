// SPDX-License-Identifier: GPL-3.0-or-later

#include "analyzer.hpp"

#include <ctime>

#include "media.hpp"
#include "stabilize.hpp"
#include "writer.hpp"

#include <cairo.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace lve {

namespace {

bool exists(const std::string &p) { return g_file_test(p.c_str(), G_FILE_TEST_EXISTS); }

int even(double v) { return std::max(2, int(std::lround(v)) & ~1); }

bool write_file(const std::string &path, const void *data, std::size_t len) {
    return g_file_set_contents(path.c_str(), static_cast<const char *>(data), gssize(len), nullptr);
}

// Copy a BGRA (or any) frame into a cairo surface cell.
int sws_matrix(AVColorSpace m) {
    switch (m) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        return SWS_CS_ITU601;
    case AVCOL_SPC_SMPTE240M:
        return SWS_CS_SMPTE240M;
    case AVCOL_SPC_FCC:
        return SWS_CS_FCC;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return SWS_CS_BT2020;
    default:
        return SWS_CS_ITU709;
    }
}

// Perf round 1 (item 13): *cache keeps the scaler between cells of a strip
// (sws_getCachedContext) instead of a new context per thumbnail.
void blit(cairo_surface_t *s, int x0, const AVFrame *f, int w, int h, const ColourTags *tags = nullptr,
          SwsContext **cache = nullptr) {
    SwsContext *local = nullptr;
    SwsContext **ctx = cache ? cache : &local;
    *ctx = sws_getCachedContext(*ctx, f->width, f->height, AVPixelFormat(f->format), w, h, AV_PIX_FMT_BGRA, SWS_AREA,
                                nullptr, nullptr, nullptr);
    SwsContext *sws = *ctx;
    if (!sws)
        return;
    if (tags) {
        // Thumbnails use the file's own matrix and range (FW1).
        sws_setColorspaceDetails(sws, sws_getCoefficients(sws_matrix(tags->matrix)), is_full_range(*tags) ? 1 : 0,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    }
    cairo_surface_flush(s);
    unsigned char *data = cairo_image_surface_get_data(s);
    const int stride = cairo_image_surface_get_stride(s);
    uint8_t *dst[4] = {data + 4 * x0, nullptr, nullptr, nullptr};
    int dst_ls[4] = {stride, 0, 0, 0};
    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dst_ls);
    if (!cache)
        sws_freeContext(local);
    // Thumbnails are opaque.
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            data[std::ptrdiff_t(y) * stride + 4 * (x0 + x) + 3] = 255;
    cairo_surface_mark_dirty(s);
}

// Perf round 1 (item 13): analyzer threads run at nice 19 under
// SCHED_BATCH (never preempting the GUI, preview or export threads, yet not
// starved like SCHED_IDLE would be while an export keeps every core busy).
void lower_priority() {
    sched_param sp{};
    sp.sched_priority = 0;
    sched_setscheduler(pid_t(syscall(SYS_gettid)), SCHED_BATCH, &sp);
    setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 19);
}

}  // namespace

std::string cache_dir(const std::string &sub) {
    std::string base;
    if (const char *env = std::getenv("LVE_CACHE_DIR"); env && *env)
        base = env;
    else
        base = std::string(g_get_user_cache_dir()) + "/lunduke-video-editor";
    const std::string dir = sub.empty() ? base : base + "/" + sub;
    g_mkdir_with_parents(dir.c_str(), 0700);
    return dir;
}

std::size_t prune_cache(int days) {
    const std::time_t now = std::time(nullptr);
    const std::time_t limit = std::time_t(days) * 24 * 3600;
    std::size_t removed = 0;
    for (const char *sub : {"proxies", "thumbs", "peaks", "conform", "grades", "stab"}) {
        const std::string dir = cache_dir(sub);
        GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
        if (!d)
            continue;
        while (const char *name = g_dir_read_name(d)) {
            const std::string f = dir + "/" + name;
            struct stat st {};
            if (::lstat(f.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                continue;
            const std::time_t last = std::max(st.st_atime, st.st_mtime);
            if (now - last > limit && ::unlink(f.c_str()) == 0)
                ++removed;
        }
        g_dir_close(d);
    }
    return removed;
}

std::string Analyzer::key_for(const std::string &path) {
    struct stat st {};
    // "r1": thumbnails and proxies are upright (camera rotation applied),
    // so caches made before that are not reused.
    // "r2": proxies keep the source's own range and matrix values and carry
    // its (resolved) colour tags, so they convert exactly like the original.
    std::string id = path + "|r2";
    if (::stat(path.c_str(), &st) == 0)
        id += "|" + std::to_string((long long)st.st_size) + "|" + std::to_string((long long)st.st_mtime);
    gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, id.c_str(), -1);
    std::string key = std::string(sum).substr(0, 24);
    g_free(sum);
    return key;
}

bool Analyzer::wants_proxy(const MediaItem &m) {
    return m.type == MediaType::Video && m.has_video && (m.width > 1280 || m.height > 720);
}

int Analyzer::proxy_width(int sw, int divisor) {
    const int d = divisor == 4 ? 4 : 2;
    return std::clamp(even(double(sw) / d), 480, 1920);
}

std::string Analyzer::proxy_file(const MediaItem &m, int divisor) const {
    // 960 px wide keeps the name earlier versions used, so their proxies
    // are reused.
    const int w = proxy_width(m.width, divisor);
    const std::string key = key_for(m.path);
    return cache_dir("proxies") + "/" + key + (w == 960 ? std::string() : "-w" + std::to_string(w)) + ".mp4";
}

Analyzer::Analyzer() {
    // Half the cores, at most three: the editor and the preview keep the rest.
    const unsigned hc = std::max(1u, std::thread::hardware_concurrency());
    int n = int(std::clamp(hc / 2, 1u, 3u));
    if (const char *env = std::getenv("LVE_ANALYZER_THREADS"); env && std::atoi(env) > 0)
        n = std::min(8, std::atoi(env));
    for (int i = 0; i < n; ++i)
        threads_.emplace_back([this] { run(); });
    // Perf round 1 (item 1): waveform peaks have a lane of their own, so a
    // file's waveform never waits behind other files' thumbnails and proxies.
    threads_.emplace_back([this] { run_peaks(); });
    // Round 6A: cached peaks/thumbs/proxies load off the UI thread.
    threads_.emplace_back([this] { run_cache(); });
}

void Analyzer::set_paused(bool on) {
    paused_ = on;
    if (!on)
        cv_.notify_all();
}

void Analyzer::wait_unpaused() {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [&] { return quit_ || !paused_; });
}

int Analyzer::rank_of(const std::string &path) const {
    if (visible_.count(path))
        return 0;
    if (priority_.count(path))
        return 1;
    return 2;
}

void Analyzer::sort_queues() {
    auto by_rank = [this](const MediaItem &a, const MediaItem &b) { return rank_of(a.path) < rank_of(b.path); };
    std::stable_sort(queue_.begin(), queue_.end(), by_rank);
    std::stable_sort(peaks_queue_.begin(), peaks_queue_.end(), by_rank);
    std::stable_sort(cache_queue_.begin(), cache_queue_.end(), by_rank);
    std::stable_sort(conform_queue_.begin(), conform_queue_.end(),
                     [this](const ConformJob &a, const ConformJob &b) { return rank_of(a.path) < rank_of(b.path); });
}

void Analyzer::prioritize(const std::set<std::string> &paths) {
    prioritize(paths, paths);
}

void Analyzer::prioritize(const std::set<std::string> &on_screen, const std::set<std::string> &on_timeline) {
    std::lock_guard<std::mutex> lock(mutex_);
    visible_ = on_screen;
    priority_ = on_timeline;
    for (const auto &p : on_screen)
        priority_.insert(p);
    sort_queues();
}

void Analyzer::set_proxy_divisor(int d) {
    d = d == 4 ? 4 : 2;
    if (divisor_.exchange(d) == d)
        return;
    std::vector<std::string> ready;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto &[path, r] : results_) {
            if (!r.want_proxy)
                continue;
            auto it = items_.find(path);
            if (it == items_.end())
                continue;
            const std::string want = proxy_file(it->second, d);
            if (exists(want)) {
                r.proxy = want;
                ready.push_back(path);
            } else if (proxies_ && !working_.count(path) &&
                       std::none_of(queue_.begin(), queue_.end(), [&](const MediaItem &q) { return q.path == path; })) {
                queue_.push_back(it->second);
            }
        }
        sort_queues();
    }
    cv_.notify_all();
    for (const auto &p : ready)
        notify(p, AnalyzeProxy);
}

Analyzer::~Analyzer() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
        quitting_ = true;
        queue_.clear();
        conform_queue_.clear();
        peaks_queue_.clear();
        cache_queue_.clear();
    }
    cv_.notify_all();
    for (auto &t : threads_)
        t.join();
}

void Analyzer::set_notify(std::function<void(const AnalyzeNotice &)> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    notify_ = std::move(fn);
}

void Analyzer::notify(const std::string &path, unsigned what) {
    std::function<void(const AnalyzeNotice &)> fn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = notify_;
    }
    if (fn)
        fn(AnalyzeNotice{path, what});
}

void Analyzer::set_proxies(bool on) { proxies_ = on; }

void Analyzer::enqueue_cache_load(const MediaItem &item) {
    cache_queue_.push_back(item);
}

void Analyzer::add(const MediaItem &item) {
    Result r;
    const bool cached = load_cached(item, r);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!known_.insert(item.path).second)
            return;
        items_[item.path] = item;
        results_[item.path] = r;
        if (!cached) {
            if (item.has_audio && item.type != MediaType::Image && !r.peaks)
                peaks_queue_.push_back(item);
            queue_.push_back(item);
            sort_queues();
        }
    }
    if (cached) {
        unsigned what = AnalyzeNone;
        if (r.thumbs.count)
            what |= AnalyzeThumbnails;
        if (r.peaks)
            what |= AnalyzePeaks;
        if (!r.proxy.empty())
            what |= AnalyzeProxy;
        if (what)
            notify(item.path, what);
    } else {
        cv_.notify_all();
    }
}

void Analyzer::add_async_cache(const MediaItem &item) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!known_.insert(item.path).second)
            return;
        items_[item.path] = item;
        results_[item.path] = Result{};
        results_[item.path].want_proxy = wants_proxy(item);
        enqueue_cache_load(item);
        sort_queues();
    }
    cv_.notify_all();
}

void Analyzer::run_cache() {
    lower_priority();
    for (;;) {
        MediaItem m;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return quit_ || !cache_queue_.empty(); });
            if (quit_)
                return;
            m = cache_queue_.front();
            cache_queue_.pop_front();
            ++cache_busy_;
        }
        Result r;
        const bool cached = load_cached(m, r);
        unsigned what = AnalyzeNone;
        if (r.thumbs.count)
            what |= AnalyzeThumbnails;
        if (r.peaks)
            what |= AnalyzePeaks;
        if (!r.proxy.empty())
            what |= AnalyzeProxy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            results_[m.path] = r;
            if (!cached) {
                if (m.has_audio && m.type != MediaType::Image && !r.peaks)
                    peaks_queue_.push_back(m);
                queue_.push_back(m);
                sort_queues();
            }
            --cache_busy_;
        }
        if (what)
            notify(m.path, what);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.empty() && conform_queue_.empty() && busy_ == 0 && peaks_queue_.empty() && peaks_busy_ == 0 &&
                cache_queue_.empty() && cache_busy_ == 0)
                idle_cv_.notify_all();
        }
        if (!cached)
            cv_.notify_all();
    }
}

bool Analyzer::load_cached(const MediaItem &m, Result &r) const {
    const std::string key = key_for(m.path);
    bool complete = true;
    r.want_proxy = wants_proxy(m);
    if (m.has_audio && m.type != MediaType::Image) {
        const std::string p = cache_dir("peaks") + "/" + key + ".peaks";
        gchar *data = nullptr;
        gsize len = 0;
        if (g_file_get_contents(p.c_str(), &data, &len, nullptr)) {
            r.peaks = std::make_shared<std::vector<std::uint8_t>>(data, data + len);
            g_free(data);
        } else {
            complete = false;
        }
    }
    if (m.has_video || m.type == MediaType::Image) {
        const std::string base = cache_dir("thumbs") + "/" + key;
        std::ifstream meta(base + ".txt");
        ThumbStrip t;
        long long interval = 0;
        if (meta >> t.count >> t.w >> t.h >> interval && exists(base + ".png")) {
            t.interval = interval;
            t.png = base + ".png";
            r.thumbs = t;
        } else {
            complete = false;
        }
    }
    if (r.want_proxy) {
        const int d = divisor_;
        const std::string p = proxy_file(m, d), other = proxy_file(m, d == 2 ? 4 : 2);
        if (exists(p)) {
            r.proxy = p;
        } else {
            // The other size stands in until this one is made.
            if (exists(other))
                r.proxy = other;
            if (proxies_)
                complete = false;
        }
    }
    return complete;
}

std::string Analyzer::conform_proxy_for(const std::string &path, const ConformPlan &plan) {
    if (!conform_proxy_wanted(plan))
        return {};
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = items_.find(path);
    if (it == items_.end() || !wants_proxy(it->second))
        return {};
    const int w = proxy_width(it->second.width, divisor_);
    const std::string file = conform_proxy_file(path, plan, w);
    if (exists(file))
        return file;
    if (proxies_ && conform_known_.insert(file).second) {
        conform_queue_.push_back(ConformJob{path, file, plan, w});
        cv_.notify_all();
    }
    return {};
}

std::string Analyzer::proxy_for(const std::string &path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = results_.find(path);
    return it == results_.end() ? std::string() : it->second.proxy;
}

bool Analyzer::thumbs(const std::string &path, ThumbStrip &out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = results_.find(path);
    if (it == results_.end() || it->second.thumbs.count == 0)
        return false;
    out = it->second.thumbs;
    return true;
}

std::shared_ptr<const std::vector<std::uint8_t>> Analyzer::peaks(const std::string &path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = results_.find(path);
    return it == results_.end() ? nullptr : it->second.peaks;
}

AnalyzerStatus Analyzer::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    AnalyzerStatus s;
    s.queued = int(queue_.size()) + busy_;
    if (s.current.empty() && peaks_busy_)
        s.current = "waveforms";
    s.current = current_;
    s.progress = progress_;
    const StabilizeStatus st = stabilize_status();
    s.stabilize = st.running;
    s.stabilize_current = st.current;
    s.stabilize_progress = st.progress;
    if (st.running) {
        s.queued += st.queued;
        if (s.current.empty()) {
            s.current = st.current.empty() ? "stabilize" : st.current + " (stabilize)";
            s.progress = st.progress;
        }
    }
    const StabilizeStatus fl = flow_status();
    if (fl.running) {
        s.queued += fl.queued;
        if (s.current.empty()) {
            s.current = fl.current.empty() ? "optical flow" : fl.current + " (optical flow)";
            s.progress = fl.progress;
        }
    }
    for (const auto &kv : results_) {
        if (kv.second.want_proxy) {
            ++s.proxies_wanted;
            s.proxies_ready += !kv.second.proxy.empty();
        }
    }
    return s;
}

std::vector<std::string> Analyzer::queued_paths() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    for (const auto &m : cache_queue_)
        out.push_back(m.path);
    for (const auto &m : queue_)
        out.push_back(m.path);
    for (const auto &m : peaks_queue_)
        if (std::find(out.begin(), out.end(), m.path) == out.end())
            out.push_back(m.path);
    return out;
}

bool Analyzer::wait_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return idle_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        return queue_.empty() && conform_queue_.empty() && busy_ == 0 && peaks_queue_.empty() && peaks_busy_ == 0 &&
               cache_queue_.empty() && cache_busy_ == 0;
    });
}

void Analyzer::run() {
    // Lower priority than the GUI, the preview and export.
    lower_priority();
    for (;;) {
        MediaItem item;
        ConformJob job;
        bool conform = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return quit_ || ((!queue_.empty() || !conform_queue_.empty()) && !paused_); });
            if (quit_)
                return;
            // The first queued file nobody is working on; then conform proxies.
            auto it = queue_.end();
            int best = 3;
            for (auto q = queue_.begin(); q != queue_.end(); ++q) {
                if (working_.count(q->path))
                    continue;
                const int r = rank_of(q->path);
                if (r < best) {
                    best = r;
                    it = q;
                    if (r == 0)
                        break;
                }
            }
            if (it == queue_.end() && !conform_queue_.empty()) {
                auto cj = std::min_element(conform_queue_.begin(), conform_queue_.end(),
                                           [this](const ConformJob &a, const ConformJob &b) {
                                               return rank_of(a.path) < rank_of(b.path);
                                           });
                job = *cj;
                conform_queue_.erase(cj);
                conform = true;
                ++busy_;
                gchar *base = g_path_get_basename(job.path.c_str());
                current_ = std::string(base) + " (conformed)";
                g_free(base);
                progress_ = 0;
            } else if (it == queue_.end()) {
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            } else {
                item = *it;
                queue_.erase(it);
                working_.insert(item.path);
                ++busy_;
                current_ = item.name;
                progress_ = 0;
            }
        }
        if (conform) {
            std::string err;
            if (!render_conform_proxy(job.path, job.plan, job.width, job.file, &quitting_,
                                      [this] {
                                          if (paused_)
                                              wait_unpaused();
                                      },
                                      &err, [this](double v) { progress_ = v; }) &&
                err != "cancelled")
                std::fprintf(stderr, "lunduke-video-editor: conform proxy for %s: %s\n", job.path.c_str(), err.c_str());
            {
                std::lock_guard<std::mutex> lock(mutex_);
                --busy_;
                if (busy_ == 0)
                    current_.clear();
            }
            notify(job.path, AnalyzeConform);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (queue_.empty() && conform_queue_.empty() && busy_ == 0 && cache_queue_.empty() && cache_busy_ == 0)
                    idle_cv_.notify_all();  // wait_idle() also checks the peaks lane
            }
            continue;
        }
        try {
            work(item);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "lunduke-video-editor: analysing %s: %s\n", item.path.c_str(), e.what());
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            working_.erase(item.path);
            --busy_;
            if (busy_ == 0)
                current_.clear();
        }
        unsigned what = AnalyzeNone;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = results_.find(item.path);
            if (it != results_.end()) {
                if (it->second.thumbs.count)
                    what |= AnalyzeThumbnails;
                if (!it->second.proxy.empty())
                    what |= AnalyzeProxy;
            }
        }
        if (!what)
            what = AnalyzeThumbnails;
        notify(item.path, what);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.empty() && conform_queue_.empty() && busy_ == 0 && cache_queue_.empty() && cache_busy_ == 0)
                idle_cv_.notify_all();  // wait_idle() also checks the peaks lane
        }
    }
}

void Analyzer::run_peaks() {
    lower_priority();
    for (;;) {
        MediaItem m;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return quit_ || (!peaks_queue_.empty() && !paused_); });
            if (quit_)
                return;
            auto it = std::min_element(peaks_queue_.begin(), peaks_queue_.end(),
                                       [this](const MediaItem &a, const MediaItem &b) {
                                           return rank_of(a.path) < rank_of(b.path);
                                       });
            m = *it;
            peaks_queue_.erase(it);
            ++peaks_busy_;
        }
        bool made = false;
        try {
            made = make_peaks(m);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "lunduke-video-editor: waveform of %s: %s\n", m.path.c_str(), e.what());
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --peaks_busy_;
        }
        if (made)
            notify(m.path, AnalyzePeaks);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.empty() && conform_queue_.empty() && busy_ == 0 && peaks_queue_.empty() && peaks_busy_ == 0 &&
                cache_queue_.empty() && cache_busy_ == 0)
                idle_cv_.notify_all();
        }
    }
}

// Waveform peaks: one byte (0..255) per 10 ms, the louder channel.
bool Analyzer::make_peaks(const MediaItem &m) {
    const std::string key = key_for(m.path);
    auto stopping = [this] {
        std::lock_guard<std::mutex> lock(mutex_);
        return quit_;
    };
    {
        AudioSource src(m.path);
        const std::int64_t buckets = m.duration * kPeaksPerSecond / kSecond + 1;
        auto peaks = std::make_shared<std::vector<std::uint8_t>>();
        peaks->reserve(std::size_t(buckets));
        const int per = AudioSource::kRate / kPeaksPerSecond;
        std::vector<float> buf(std::size_t(per) * 2 * 100);
        for (std::int64_t b = 0; b < buckets; b += 100) {
            if (paused_)
                wait_unpaused();
            if (stopping())
                return false;
            const int n = int(std::min<std::int64_t>(100, buckets - b));
            src.read(b * kSecond / kPeaksPerSecond, per * n, buf.data());
            for (int i = 0; i < n; ++i) {
                float peak = 0;
                for (int k = 0; k < per * 2; ++k)
                    peak = std::max(peak, std::fabs(buf[std::size_t(i * per * 2 + k)]));
                peaks->push_back(std::uint8_t(std::lround(std::min(1.0f, peak) * 255)));
            }
        }
        write_file(cache_dir("peaks") + "/" + key + ".peaks", peaks->data(), peaks->size());
        std::lock_guard<std::mutex> lock(mutex_);
        results_[m.path].peaks = peaks;
    }
    return true;
}

void Analyzer::work(const MediaItem &m) {
    const std::string key = key_for(m.path);
    Result r;
    load_cached(m, r);
    auto stopping = [this] {
        std::lock_guard<std::mutex> lock(mutex_);
        return quit_;
    };

    const std::string tbase = cache_dir("thumbs") + "/" + key;
    if (m.type == MediaType::Image && r.thumbs.count == 0) {
        int iw = 0, ih = 0;
        if (image_size(m.path, iw, ih)) {
            const double s = std::min(160.0 / iw, 90.0 / ih);
            const int w = std::max(2, int(iw * s)), h = std::max(2, int(ih * s));
            FramePtr f = load_image(m.path, 1.0, w, h);
            cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
            blit(surf, 0, f.get(), w, h);
            const std::string tmp = tbase + ".part.png";
            if (cairo_surface_write_to_png(surf, tmp.c_str()) == CAIRO_STATUS_SUCCESS) {
                g_rename(tmp.c_str(), (tbase + ".png").c_str());
                std::ofstream(tbase + ".txt") << 1 << " " << w << " " << h << " " << 0 << "\n";
                std::lock_guard<std::mutex> lock(mutex_);
                results_[m.path].thumbs = ThumbStrip{tbase + ".png", 1, w, h, 0};
            }
            cairo_surface_destroy(surf);
        }
        return;
    }
    if (!m.has_video || m.type != MediaType::Video)
        return;

    const int divisor = divisor_;
    const std::string proxy_final = proxy_file(m, divisor);
    const bool make_proxy = r.want_proxy && r.proxy != proxy_final && proxies_;
    const bool make_thumbs = r.thumbs.count == 0;
    if (!make_proxy && !make_thumbs)
        return;

    // Perf round 1 (item 1): the thumbnail strip comes first, from keyframes
    // only (one picture decoded per thumbnail, LVE_EXACT_THUMBS=1 for the
    // old exact frames), and is shown before any proxy is made.
    const char *exact_env = std::getenv("LVE_EXACT_THUMBS");
    const bool exact = exact_env && *exact_env == '1';
    if (make_thumbs && !exact) {
        if (!key_thumbs(m, tbase, stopping))
            return;
        notify(m.path, AnalyzeThumbnails);
        if (!make_proxy)
            return;
    }

    VideoSource src(m.path, 2);
    const int sw = src.width(), sh = src.height();
    const Micros dur = m.duration > 0 ? m.duration : src.duration();
    // Thumbnails: one per second up to 120, then spread out.
    const Micros interval = std::max<Micros>(kSecond, dur / 120);
    const int count = int(std::max<Micros>(1, (dur + interval - 1) / interval));
    const int tw = 128, th = std::clamp(even(128.0 * sh / std::max(1, sw)), 16, 128);
    cairo_surface_t *strip = make_thumbs && exact ? cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw * count, th) : nullptr;

    std::unique_ptr<Writer> writer;
    SwsContext *sws = nullptr;
    FramePtr pf;
    double fps = m.fps > 1 && m.fps <= 60 ? m.fps : 30.0;
    AVRational fr = av_d2q(fps, 1001000);
    const std::string proxy_tmp = proxy_final.substr(0, proxy_final.size() - 4) + ".part.mp4";
    const int pw = proxy_width(m.width > 0 ? m.width : sw, divisor), ph = even(double(pw) * sh / std::max(1, sw));
    const ColourTags tags = resolve_colour(src.colour(), sw, sh, src.pix_fmt());
    if (make_proxy) {
        WriterOptions wo;
        wo.colour = tags;
        wo.width = pw;
        wo.height = ph;
        wo.fps = fr;
        wo.audio = false;
        wo.x264_preset = "ultrafast";
        wo.crf = 22;
        wo.gop = 1;
        wo.threads = 2;
        writer = std::make_unique<Writer>(proxy_tmp, wo);
        pf = make_frame();
        pf->width = pw;
        pf->height = ph;
        pf->format = AV_PIX_FMT_YUV420P;
        check(av_frame_get_buffer(pf.get(), 0), "proxy frame");
    }
    int next_thumb = 0;
    bool ok = true;
    SwsContext *thumb_sws = nullptr;
    const Micros step = make_proxy ? Micros(kSecond / fps) : interval;
    for (std::int64_t k = 0;; ++k) {
        const Micros t = make_proxy ? av_rescale(k, kSecond * fr.den, fr.num) : k * step;
        if (t >= dur)
            break;
        if (paused_)
            wait_unpaused();
        if (stopping()) {
            ok = false;
            break;
        }
        const AVFrame *f = src.frame_at(t);
        if (!f)
            break;
        if (writer) {
            sws = sws_getCachedContext(sws, f->width, f->height, AVPixelFormat(f->format), pw, ph, AV_PIX_FMT_YUV420P,
                                       SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (sws) {
                // Keep the values as they are (no range or matrix change):
                // the proxy is tagged like the source.
                const int full = is_full_range(tags) ? 1 : 0;
                const int *k = sws_getCoefficients(SWS_CS_DEFAULT);
                sws_setColorspaceDetails(sws, k, full, k, full, 0, 1 << 16, 1 << 16);
            }
            check(av_frame_make_writable(pf.get()), "proxy writable");
            sws_scale(sws, f->data, f->linesize, 0, f->height, pf->data, pf->linesize);
            pf->pts = k;
            writer->video(pf.get());
        }
        while (strip && next_thumb < count && Micros(next_thumb) * interval <= t) {
            blit(strip, next_thumb * tw, f, tw, th, &tags, &thumb_sws);
            ++next_thumb;
        }
        progress_ = 0.1 + 0.9 * double(t) / double(dur);
    }
    sws_freeContext(sws);
    sws_freeContext(thumb_sws);
    if (writer) {
        try {
            writer->finish();
        } catch (...) {
            ok = false;
        }
        writer.reset();
        const std::string &final_path = proxy_final;
        if (ok && g_rename(proxy_tmp.c_str(), final_path.c_str()) == 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (divisor_ == divisor || results_[m.path].proxy.empty())
                results_[m.path].proxy = final_path;
        } else {
            g_unlink(proxy_tmp.c_str());
        }
    }
    if (strip) {
        if (ok && next_thumb > 0) {
            const std::string tmp = tbase + ".part.png";
            if (cairo_surface_write_to_png(strip, tmp.c_str()) == CAIRO_STATUS_SUCCESS &&
                g_rename(tmp.c_str(), (tbase + ".png").c_str()) == 0) {
                std::ofstream(tbase + ".txt") << next_thumb << " " << tw << " " << th << " " << (long long)interval
                                              << "\n";
                std::lock_guard<std::mutex> lock(mutex_);
                results_[m.path].thumbs = ThumbStrip{tbase + ".png", next_thumb, tw, th, interval};
            }
        }
        cairo_surface_destroy(strip);
    }
}

// Perf round 1 (item 1): one thumbnail per interval from the keyframe at or
// before each cell's time; cells that share a keyframe are copied.
bool Analyzer::key_thumbs(const MediaItem &m, const std::string &tbase, const std::function<bool()> &stopping) {
    VideoSource src(m.path, 1);
    const int sw = src.width(), sh = src.height();
    const Micros dur = m.duration > 0 ? m.duration : src.duration();
    const Micros interval = std::max<Micros>(kSecond, dur / 120);
    const int count = int(std::max<Micros>(1, (dur + interval - 1) / interval));
    const int tw = 128, th = std::clamp(even(128.0 * sh / std::max(1, sw)), 16, 128);
    const ColourTags tags = resolve_colour(src.colour(), sw, sh, src.pix_fmt());
    cairo_surface_t *strip = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw * count, th);
    SwsContext *sws = nullptr;
    Micros last_key = INT64_MIN;
    int made = 0;
    bool ok = true;
    for (int i = 0; i < count; ++i) {
        if (paused_)
            wait_unpaused();
        if (stopping()) {
            ok = false;
            break;
        }
        const Micros t = Micros(i) * interval;
        Micros kp = INT64_MIN;
        const AVFrame *f = src.key_frame_at(t, &kp);
        if (!f)
            break;
        if (i > 0 && kp == last_key) {
            // Same keyframe as the cell before: copy that cell.
            cairo_surface_flush(strip);
            unsigned char *d = cairo_image_surface_get_data(strip);
            const int stride = cairo_image_surface_get_stride(strip);
            for (int y = 0; y < th; ++y)
                std::memcpy(d + std::ptrdiff_t(y) * stride + 4 * i * tw, d + std::ptrdiff_t(y) * stride + 4 * (i - 1) * tw,
                            std::size_t(4 * tw));
            cairo_surface_mark_dirty(strip);
        } else {
            blit(strip, i * tw, f, tw, th, &tags, &sws);
        }
        last_key = kp;
        made = i + 1;
        progress_ = 0.1 + 0.9 * double(i + 1) / count;
    }
    sws_freeContext(sws);
    if (ok && made > 0) {
        const std::string tmp = tbase + ".part.png";
        if (cairo_surface_write_to_png(strip, tmp.c_str()) == CAIRO_STATUS_SUCCESS &&
            g_rename(tmp.c_str(), (tbase + ".png").c_str()) == 0) {
            std::ofstream(tbase + ".txt") << made << " " << tw << " " << th << " " << (long long)interval << "\n";
            std::lock_guard<std::mutex> lock(mutex_);
            results_[m.path].thumbs = ThumbStrip{tbase + ".png", made, tw, th, interval};
        }
    }
    cairo_surface_destroy(strip);
    return ok;
}

}  // namespace lve
