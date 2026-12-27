// SPDX-License-Identifier: GPL-3.0-or-later
#include "render_util.hpp"

#include "../engine/compositor.hpp"
#include "../engine/overlay_render.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>

using namespace lve;

namespace ui {

FrameRgba frame_rgba(const Project &p, Micros t, int width, bool effects) {
    FrameRgba out;
    if (p.width <= 0 || width <= 0)
        return out;
    try {
        CompositorOptions o;
        o.scale = std::min(1.0, double(width) / p.width);
        o.out_format = AV_PIX_FMT_RGBA;
        o.effects = effects;
        o.fast_scaling = true;
        o.preview = true;
        o.frame_cache_mb = 0;  // one frame, then gone
        Compositor c(p, o);
        FramePtr f = c.render(t);
        if (!f || f->width <= 0)
            return out;
        out.w = f->width;
        out.h = f->height;
        out.px.resize(std::size_t(out.w) * std::size_t(out.h) * 4);
        for (int y = 0; y < out.h; ++y)
            std::memcpy(out.px.data() + std::size_t(y) * std::size_t(out.w) * 4,
                        f->data[0] + std::ptrdiff_t(y) * f->linesize[0], std::size_t(out.w) * 4);
        return out;
    } catch (const std::exception &) {
        return {};
    }
}

Glib::RefPtr<Gdk::Pixbuf> pixbuf_from_rgba(const FrameRgba &f) {
    if (f.w <= 0 || f.h <= 0 || f.px.size() < std::size_t(f.w) * std::size_t(f.h) * 4)
        return {};
    auto pb = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB, true, 8, f.w, f.h);
    for (int y = 0; y < f.h; ++y)
        std::memcpy(pb->get_pixels() + std::ptrdiff_t(y) * pb->get_rowstride(),
                    f.px.data() + std::size_t(y) * std::size_t(f.w) * 4, std::size_t(f.w) * 4);
    return pb;
}

Glib::RefPtr<Gdk::Pixbuf> frame_pixbuf(const Project &p, Micros t, int width, bool effects) {
    return pixbuf_from_rgba(frame_rgba(p, t, width, effects));
}

const std::vector<std::string> &title_presets() {
    static const std::vector<std::string> v = {"Lower third", "Title card", "Caption", "End slate", "Rolling Credits"};
    return v;
}

Clip title_preset(const std::string &preset, const Project &p, Micros t, double text_scale) {
    Clip c;
    c.kind = ClipKind::Text;
    c.fit = false;
    c.start = t;
    c.in = 0;
    c.out = 5 * kSecond;
    TextStyle &s = c.text;
    if (preset == "Title card") {
        s.text = "Big Title\nA subtitle";
        s.size = 96;
        s.align = 1;
        s.box = false;
        s.accent = 0;
        s.outline_width = 3;
        s.anim_in = s.anim_out = TextAnim::Fade;
    } else if (preset == "Caption") {
        s.text = "Caption text";
        s.size = 36;
        s.bold = false;
        s.align = 1;
        s.accent = 0;
        s.anim_in = s.anim_out = TextAnim::None;
    } else if (preset == "End slate") {
        s.text = "Thanks for watching\nlunduke.com";
        s.size = 72;
        s.align = 1;
        s.anim_in = TextAnim::SlideUp;
    } else if (preset == "Rolling Credits") {
        s.text = "Rolling Credits\nDirected by\nEdited by\nMusic by";
        s.size = 48;
        s.align = 1;
        s.box = false;
        s.accent = 0;
        s.anim_in = TextAnim::Roll;
        s.anim_out = TextAnim::None;
        c.out = 8 * kSecond;
    } else {  // Lower third
        s.text = "Name Here\nTitle or topic";
        s.anim_in = TextAnim::SlideUp;
    }
    if (text_scale != 1.0)
        s.size = std::max(1.0, std::round(s.size * text_scale));
    s = framed_text(s, p.width);
    c.name = s.text.substr(0, s.text.find('\n'));
    int w = 0, h = 0;
    text_size(s, 1.0, w, h);
    if (preset == "Lower third") {
        c.xf.x = std::round(p.width * 0.06);
        c.xf.y = std::round(p.height * 0.72);
    } else if (preset == "Caption") {
        c.xf.x = std::round((p.width - w) / 2.0);
        c.xf.y = std::round(p.height * 0.94 - h);
    } else {
        c.xf.x = std::round((p.width - w) / 2.0);
        c.xf.y = std::round((p.height - h) / 2.0);
    }
    return c;
}

Glib::RefPtr<Gdk::Pixbuf> title_preview(const std::string &name, int width, int height, int step) {
    static std::map<std::pair<std::string, std::array<int, 3>>, Glib::RefPtr<Gdk::Pixbuf>> cache;
    auto key = std::make_pair(name, std::array<int, 3>{width, height, step});
    auto it = cache.find(key);
    if (it != cache.end())
        return it->second;
    Project p;
    // A small frame, so the text in a tile about 130 px wide is readable (a
    // 36 px caption in 1080p would be two pixels tall at tile size). The
    // small presets also get larger text here, or they are a smudge.
    // The frame takes the tile's shape, so a title near the bottom edge is
    // not cut off when the tile is wider than 16:9.
    p.width = 960;
    p.height = 540;
    if (width > 0 && height > 0)
        p.height = std::clamp(int(std::lround(960.0 * height / width / 2)) * 2, 360, 720);
    const int tr = p.add_track(TrackKind::Overlay, "Titles");
    const double boost = name == "Caption"       ? 1.8
                         : name == "Lower third" ? 1.15
                         : name == "End slate"   ? 0.8
                                                 : 1.0;
    Clip c = title_preset(name, p, 0, boost);
    {
        // Keep the whole title inside the small frame.
        int tw = 0, th = 0;
        text_size(c.text, 1.0, tw, th);
        c.xf.y = std::max(0.0, std::min(c.xf.y, std::floor(p.height * 0.90 - th)));
        c.xf.x = std::max(0.0, std::min(c.xf.x, std::floor(p.width - tw - 4.0)));
    }
    p.add_clip(tr, c);
    // Mid-clip, after the animation in.
    // Settled: mid-clip. A hover step: through the half-second animation in.
    const Micros at = step < 0 ? 2 * kSecond : Micros(std::min(step, 7) * kSecond * 0.6 / 7);
    auto pb = frame_pixbuf(p, at, width);
    if (pb) {
        // A dusk backdrop instead of black, so boxes and outlines show.
        auto bg = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB, true, 8, pb->get_width(), pb->get_height());
        const int W = bg->get_width(), H = bg->get_height(), rs = bg->get_rowstride();
        guint8 *d = bg->get_pixels();
        const guint8 *s = pb->get_pixels();
        const int srs = pb->get_rowstride();
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const double fy = double(y) / H, fx = double(x) / W;
                const double br = 0.16 + 0.10 * fx, bgc = 0.20 + 0.08 * (1 - fy), bb = 0.32 - 0.10 * fy;
                guint8 *o = d + y * rs + x * 4;
                const guint8 *i = s + y * srs + x * 4;
                // The render is opaque black where nothing is drawn: use luma as a key.
                const double a = std::min(1.0, (i[0] + i[1] + i[2]) / 3.0 / 40.0);
                o[0] = guint8(std::lround(i[0] * a + br * 255 * (1 - a)));
                o[1] = guint8(std::lround(i[1] * a + bgc * 255 * (1 - a)));
                o[2] = guint8(std::lround(i[2] * a + bb * 255 * (1 - a)));
                o[3] = 255;
            }
        pb = bg;
    }
    cache[key] = pb;
    return pb;
}

const std::vector<TitleLook> &title_looks() {
    static const std::vector<TitleLook> v = {
        {"Clean",
         [](TextStyle &s) {
             s.box = false;
             s.accent = 0;
             s.outline_width = 0;
             s.shadow = true;
             s.color = 0xffffffff;
         }},
        {"Boxed",
         [](TextStyle &s) {
             s.box = true;
             s.box_color = 0xb4141a24;
             s.accent = 0;
             s.outline_width = 0;
             s.color = 0xffffffff;
         }},
        {"LCOS bar",
         [](TextStyle &s) {
             s.box = true;
             s.box_color = 0xc8101418;
             s.accent = 0xff39ff14;
             s.outline_width = 0;
             s.color = 0xffffffff;
         }},
        {"Outline",
         [](TextStyle &s) {
             s.box = false;
             s.accent = 0;
             s.outline = 0xff000000;
             s.outline_width = 4;
             s.shadow = false;
             s.color = 0xffffffff;
         }},
        {"Bold yellow",
         [](TextStyle &s) {
             s.box = false;
             s.accent = 0;
             s.bold = true;
             s.outline = 0xff000000;
             s.outline_width = 3;
             s.color = 0xffffd23a;
         }},
    };
    return v;
}

}  // namespace ui
