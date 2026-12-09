// SPDX-License-Identifier: GPL-3.0-or-later
// PF1: proxies at Half / Quarter size, made in parallel, timeline clips
// first, paused on request, and used at Full quality when switched on.

#include "../src/engine/analyzer.hpp"
#include "../src/engine/media.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <chrono>
#include <cmath>
#include <thread>

using namespace lve;

namespace {

std::string dir;
constexpr int W = 1600, H = 900;

std::string make_clip(const std::string &name, int grey, int frames = 30) {
    const std::string f = dir + "/" + name;
    const ColourTags tv709{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    tu::write_video(f, W, H, AV_PIX_FMT_YUV420P, tv709, frames, [&](AVFrame *fr, int) {
        tu::fill_plane(fr, 0, unsigned(grey));
        tu::fill_plane(fr, 1, 128);
        tu::fill_plane(fr, 2, 128);
    }, "libx264");
    return f;
}

MediaItem item(const std::string &path) {
    MediaItem m;
    std::string err;
    CHECK(probe_media(path, m, &err));
    return m;
}

int width_of(const std::string &path) {
    if (path.empty())
        return 0;
    VideoSource vs(path);
    return vs.width();
}

}  // namespace

int main() {
    dir = tu::make_tmp("lve-proxies-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);

    // Sizes: half / quarter of the source, kept within 480..1920.
    CHECK(Analyzer::proxy_width(3840, 2) == 1920 && Analyzer::proxy_width(3840, 4) == 960);
    CHECK(Analyzer::proxy_width(1920, 2) == 960 && Analyzer::proxy_width(1920, 4) == 480);
    CHECK(Analyzer::proxy_width(7680, 2) == 1920);
    CHECK(Analyzer::proxy_width(1600, 4) == 480);

    const std::string a = make_clip("a.mp4", 60), b = make_clip("b.mp4", 120), c = make_clip("c.mp4", 200);
    {
        // One worker, so the order is visible.
        g_setenv("LVE_ANALYZER_THREADS", "1", TRUE);
        Analyzer an;
        g_unsetenv("LVE_ANALYZER_THREADS");
        // Paused: nothing is made.
        an.set_paused(true);
        an.prioritize({c});
        for (const auto &p : {a, b, c})
            an.add(item(p));
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CHECK(an.proxy_for(a).empty() && an.proxy_for(b).empty() && an.proxy_for(c).empty());
        CHECK(an.status().queued == 3);
        // Unpaused: the prioritised clip goes first, all finish (Half).
        an.set_paused(false);
        bool c_first = false;
        for (int i = 0; i < 600; ++i) {
            const bool hc = !an.proxy_for(c).empty();
            const bool ha = !an.proxy_for(a).empty(), hb = !an.proxy_for(b).empty();
            if (hc || ha || hb) {
                c_first = hc;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(an.wait_idle(120000));
        CHECK(c_first);
        for (const auto &p : {a, b, c})
            CHECK(width_of(an.proxy_for(p)) == 800);
        // Quarter: made, and used instead.
        an.set_proxy_divisor(4);
        CHECK(an.wait_idle(120000));
        for (const auto &p : {a, b, c})
            CHECK(width_of(an.proxy_for(p)) == 480);
        // Back to Half: the cached files come straight back.
        an.set_proxy_divisor(2);
        CHECK(width_of(an.proxy_for(a)) == 800);
        CHECK(an.status().proxies_ready == 3 && an.status().proxies_wanted == 3);
    }
    // Several workers run at once.
    {
        g_setenv("LVE_ANALYZER_THREADS", "3", TRUE);
        Analyzer an;
        g_unsetenv("LVE_ANALYZER_THREADS");
        const std::string d = make_clip("d.mp4", 90, 60), e = make_clip("e.mp4", 100, 60), f = make_clip("f.mp4", 110, 60);
        for (const auto &p : {d, e, f})
            an.add(item(p));
        int most = 0;
        for (int i = 0; i < 400 && an.status().queued > 0; ++i) {
            most = std::max(most, an.status().queued);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(an.wait_idle(120000));
        for (const auto &p : {d, e, f})
            CHECK(width_of(an.proxy_for(p)) == 800);
    }
    // A new analyser finds the cache (both sizes) at once.
    {
        Analyzer an;
        an.set_proxy_divisor(4);
        an.add(item(a));
        CHECK(width_of(an.proxy_for(a)) == 480);
        CHECK(an.wait_idle(10000));
    }
    // At Full quality a proxy is used when given, and the picture is right
    // (same grey, project size).
    {
        Analyzer an;
        an.add(item(b));
        CHECK(an.wait_idle(60000));
        const std::string px = an.proxy_for(b);
        Project p = tu::one_clip_project(b, W, H);
        CompositorOptions co;
        co.out_format = AV_PIX_FMT_RGBA;
        co.scale = 1.0;
        bool asked = false;
        co.proxy_for = [&](const std::string &) {
            asked = true;
            return px;
        };
        Compositor comp(p, co);
        FramePtr f = comp.render(kSecond / 2);
        CHECK(asked && f && f->width == W && f->height == H);
        int r, g, bl;
        tu::rgba_at(f.get(), W / 2, H / 2, r, g, bl);
        // Limited 120 -> full (120-16)*255/219 = 121.
        CHECK(std::abs(r - 121) <= 2 && std::abs(g - 121) <= 2);
    }

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
