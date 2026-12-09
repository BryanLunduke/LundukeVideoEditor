// SPDX-License-Identifier: GPL-3.0-or-later

#include "analyzer.hpp"

#include "media.hpp"
#include "writer.hpp"

#include <cairo.h>
#include <glib.h>
#include <glib/gstdio.h>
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

void blit(cairo_surface_t *s, int x0, const AVFrame *f, int w, int h, const ColourTags *tags = nullptr) {
    SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), w, h, AV_PIX_FMT_BGRA, SWS_AREA,
                                     nullptr, nullptr, nullptr);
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
    sws_freeContext(sws);
    // Thumbnails are opaque.
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            data[std::ptrdiff_t(y) * stride + 4 * (x0 + x) + 3] = 255;
    cairo_surface_mark_dirty(s);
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

Analyzer::Analyzer() { thread_ = std::thread([this] { run(); }); }

Analyzer::~Analyzer() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    thread_.join();
}

void Analyzer::set_notify(std::function<void(const std::string &)> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    notify_ = std::move(fn);
}

void Analyzer::notify(const std::string &path) {
    std::function<void(const std::string &)> fn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = notify_;
    }
    if (fn)
        fn(path);
}

void Analyzer::set_proxies(bool on) { proxies_ = on; }

void Analyzer::add(const MediaItem &item) {
    Result r;
    const bool cached = load_cached(item, r);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!known_.insert(item.path).second)
            return;
        results_[item.path] = r;
        if (!cached)
            queue_.push_back(item);
    }
    if (cached)
        notify(item.path);
    else
        cv_.notify_all();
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
        const std::string p = cache_dir("proxies") + "/" + key + ".mp4";
        if (exists(p))
            r.proxy = p;
        else if (proxies_)
            complete = false;
    }
    return complete;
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
    s.queued = int(queue_.size()) + (busy_ ? 1 : 0);
    s.current = current_;
    s.progress = progress_;
    for (const auto &kv : results_) {
        if (kv.second.want_proxy) {
            ++s.proxies_wanted;
            s.proxies_ready += !kv.second.proxy.empty();
        }
    }
    return s;
}

bool Analyzer::wait_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return idle_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return queue_.empty() && !busy_; });
}

void Analyzer::run() {
    // Lower priority than the GUI, the preview and export.
    setpriority(PRIO_PROCESS, pid_t(syscall(SYS_gettid)), 10);
    for (;;) {
        MediaItem item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            busy_ = false;
            current_.clear();
            if (queue_.empty())
                idle_cv_.notify_all();
            cv_.wait(lock, [&] { return quit_ || !queue_.empty(); });
            if (quit_)
                return;
            item = queue_.front();
            queue_.pop_front();
            busy_ = true;
            current_ = item.name;
            progress_ = 0;
        }
        try {
            work(item);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "lunduke-video-editor: analysing %s: %s\n", item.path.c_str(), e.what());
        }
        notify(item.path);
    }
}

void Analyzer::work(const MediaItem &m) {
    const std::string key = key_for(m.path);
    Result r;
    load_cached(m, r);
    auto stopping = [this] {
        std::lock_guard<std::mutex> lock(mutex_);
        return quit_;
    };

    // Waveform peaks: one byte (0..255) per 10 ms, the louder channel.
    if (m.has_audio && m.type != MediaType::Image && !r.peaks) {
        AudioSource src(m.path);
        const std::int64_t buckets = m.duration * kPeaksPerSecond / kSecond + 1;
        auto peaks = std::make_shared<std::vector<std::uint8_t>>();
        peaks->reserve(std::size_t(buckets));
        const int per = AudioSource::kRate / kPeaksPerSecond;
        std::vector<float> buf(std::size_t(per) * 2 * 100);
        for (std::int64_t b = 0; b < buckets; b += 100) {
            if (stopping())
                return;
            const int n = int(std::min<std::int64_t>(100, buckets - b));
            src.read(b * kSecond / kPeaksPerSecond, per * n, buf.data());
            for (int i = 0; i < n; ++i) {
                float peak = 0;
                for (int k = 0; k < per * 2; ++k)
                    peak = std::max(peak, std::fabs(buf[std::size_t(i * per * 2 + k)]));
                peaks->push_back(std::uint8_t(std::lround(std::min(1.0f, peak) * 255)));
            }
            progress_ = m.has_video ? 0.1 * double(b) / buckets : double(b) / buckets;
        }
        write_file(cache_dir("peaks") + "/" + key + ".peaks", peaks->data(), peaks->size());
        r.peaks = peaks;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            results_[m.path].peaks = peaks;
        }
        notify(m.path);
    }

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

    const bool make_proxy = r.want_proxy && r.proxy.empty() && proxies_;
    const bool make_thumbs = r.thumbs.count == 0;
    if (!make_proxy && !make_thumbs)
        return;

    VideoSource src(m.path, 2);
    const int sw = src.width(), sh = src.height();
    const Micros dur = m.duration > 0 ? m.duration : src.duration();
    // Thumbnails: one per second up to 120, then spread out.
    const Micros interval = std::max<Micros>(kSecond, dur / 120);
    const int count = int(std::max<Micros>(1, (dur + interval - 1) / interval));
    const int tw = 128, th = std::clamp(even(128.0 * sh / std::max(1, sw)), 16, 128);
    cairo_surface_t *strip = make_thumbs ? cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw * count, th) : nullptr;

    std::unique_ptr<Writer> writer;
    SwsContext *sws = nullptr;
    FramePtr pf;
    double fps = m.fps > 1 && m.fps <= 60 ? m.fps : 30.0;
    AVRational fr = av_d2q(fps, 1001000);
    const std::string proxy_tmp = cache_dir("proxies") + "/" + key + ".part.mp4";
    const int pw = 960, ph = even(960.0 * sh / std::max(1, sw));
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
    const Micros step = make_proxy ? Micros(kSecond / fps) : interval;
    for (std::int64_t k = 0;; ++k) {
        const Micros t = make_proxy ? av_rescale(k, kSecond * fr.den, fr.num) : k * step;
        if (t >= dur)
            break;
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
            blit(strip, next_thumb * tw, f, tw, th, &tags);
            ++next_thumb;
        }
        progress_ = 0.1 + 0.9 * double(t) / double(dur);
    }
    sws_freeContext(sws);
    if (writer) {
        try {
            writer->finish();
        } catch (...) {
            ok = false;
        }
        writer.reset();
        const std::string final_path = cache_dir("proxies") + "/" + key + ".mp4";
        if (ok && g_rename(proxy_tmp.c_str(), final_path.c_str()) == 0) {
            std::lock_guard<std::mutex> lock(mutex_);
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

}  // namespace lve
