// SPDX-License-Identifier: GPL-3.0-or-later

#include "overlay_render.hpp"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <string>

namespace lve {

namespace {

void set_argb(cairo_t *cr, std::uint32_t c) {
    cairo_set_source_rgba(cr, ((c >> 16) & 0xff) / 255.0, ((c >> 8) & 0xff) / 255.0, (c & 0xff) / 255.0,
                          ((c >> 24) & 0xff) / 255.0);
}

void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

// Cairo ARGB32 is premultiplied native-endian (B,G,R,A bytes on x86). The
// overlay filter wants straight alpha, so divide it back out once here.
FramePtr surface_to_frame(cairo_surface_t *s) {
    cairo_surface_flush(s);
    const int w = cairo_image_surface_get_width(s);
    const int h = cairo_image_surface_get_height(s);
    const int stride = cairo_image_surface_get_stride(s);
    const unsigned char *src = cairo_image_surface_get_data(s);
    FramePtr f = make_frame();
    f->width = w;
    f->height = h;
    f->format = AV_PIX_FMT_BGRA;
    check(av_frame_get_buffer(f.get(), 0), "overlay frame");
    for (int y = 0; y < h; ++y) {
        const unsigned char *in = src + std::ptrdiff_t(y) * stride;
        unsigned char *out = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
        for (int x = 0; x < w; ++x) {
            const unsigned a = in[4 * x + 3];
            if (a == 0) {
                std::memset(out + 4 * x, 0, 4);
                continue;
            }
            if (a == 255) {
                out[4 * x + 0] = in[4 * x + 0];
                out[4 * x + 1] = in[4 * x + 1];
                out[4 * x + 2] = in[4 * x + 2];
                out[4 * x + 3] = 255;
                continue;
            }
            for (int c = 0; c < 3; ++c)
                out[4 * x + c] = static_cast<unsigned char>(std::min(255u, (in[4 * x + c] * 255u + a / 2) / a));
            out[4 * x + 3] = static_cast<unsigned char>(a);
        }
    }
    return f;
}

std::string text_markup(const TextStyle &style) {
    if (style.even_lines) {
        gchar *all = g_markup_escape_text(style.text.c_str(), -1);
        std::string m = std::string("<span weight=\"") + (style.bold ? "bold" : "normal") + "\">" + all + "</span>";
        g_free(all);
        return m;
    }
    std::string first = style.text, rest;
    const auto nl = style.text.find('\n');
    if (nl != std::string::npos) {
        first = style.text.substr(0, nl);
        rest = style.text.substr(nl + 1);
    }
    gchar *title = g_markup_escape_text(first.c_str(), -1);
    std::string m = std::string("<span weight=\"") + (style.bold ? "bold" : "normal") + "\">" + title + "</span>";
    g_free(title);
    if (!rest.empty()) {
        gchar *sub = g_markup_escape_text(rest.c_str(), -1);
        m += std::string("\n<span size=\"68%\" weight=\"normal\">") + sub + "</span>";
        g_free(sub);
    }
    return m;
}

struct Geometry {
    PangoFontDescription *desc = nullptr;
    std::string markup;
    int tw = 0, th = 0;
    double pad = 0, bar = 0, outline = 0, shadow = 0;
    int w = 2, h = 2;
    int wrap = 0;  // pixels
};

void setup_layout(PangoLayout *layout, const TextStyle &style, const Geometry &g) {
    pango_layout_set_font_description(layout, g.desc);
    pango_layout_set_markup(layout, g.markup.c_str(), -1);
    if (g.wrap > 0) {
        pango_layout_set_width(layout, g.wrap * PANGO_SCALE);
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    }
    pango_layout_set_alignment(layout, style.align == 1   ? PANGO_ALIGN_CENTER
                                       : style.align == 2 ? PANGO_ALIGN_RIGHT
                                                          : PANGO_ALIGN_LEFT);
}

Geometry measure(const TextStyle &style, double scale) {
    Geometry g;
    g.desc = pango_font_description_from_string(style.font.empty() ? "Sans" : style.font.c_str());
    // Defence in depth for review-1 B6: files are clamped to 4-1000 on load;
    // an API caller past that would make cairo fail (and leak) in its own
    // font code, so the same bound applies here.
    const double pt = std::clamp(style.size, 1.0, 1000.0);
    pango_font_description_set_size(g.desc, std::max(1, int(std::lround(pt * scale * PANGO_SCALE))));
    pango_font_description_set_style(g.desc, style.italic ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    g.markup = style.text.empty() ? std::string(" ") : text_markup(style);
    g.wrap = style.wrap > 0 ? std::max(1, int(std::lround(style.wrap * scale))) : 0;
    cairo_surface_t *probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *pcr = cairo_create(probe);
    PangoLayout *layout = pango_cairo_create_layout(pcr);
    setup_layout(layout, style, g);
    pango_layout_get_pixel_size(layout, &g.tw, &g.th);
    if (g.wrap > 0) {
        // Keep the layout wrap width. Shrinking it to the widest line plus
        // one pixel reflows the text onto extra lines, and a long title then
        // grows taller than the frame. Size the bitmap to the wrap width so
        // centred lines stay inside the picture.
        g.tw = std::max(g.tw, g.wrap);
    }
    g_object_unref(layout);
    cairo_destroy(pcr);
    cairo_surface_destroy(probe);
    g.pad = style.box ? style.padding * scale : 0;
    g.bar = style.box && style.accent ? std::max(2.0, 8 * scale) : 0.0;
    g.outline = style.outline_width * scale;
    g.shadow = style.shadow ? std::max(1.0, 2 * scale) : 0;
    const double extra = std::ceil(g.outline + g.shadow) + 2;
    g.w = std::max(2, int(std::ceil(g.tw + 2 * g.pad + g.bar + 2 * extra)));
    g.h = std::max(2, int(std::ceil(g.th + 2 * g.pad + 2 * extra)));
    return g;
}

}  // namespace

Clip caption_view(const Project &p, const Track &t, const Clip &c) {
    Clip v = c;
    v.text = t.caption_style;
    v.text.text = c.text.text;
    v.text.even_lines = true;
    v.text.anim_in = v.text.anim_out = TextAnim::None;
    v.text.wrap = int(p.width * 0.84);
    // Caption sizes are for a 1080-line frame; other sizes scale to match.
    const double k = p.height > 0 ? p.height / 1080.0 : 1.0;
    v.text.size = std::max(4.0, v.text.size * k);
    v.text.padding = int(std::lround(v.text.padding * k));
    v.text.outline_width *= k;
    v.fit = false;
    v.xf = Transform{};
    v.keys.clear();
    int w = 0, h = 0;
    text_size(v.text, 1.0, w, h);
    const double margin = p.height * 0.06;
    v.xf.x = std::round((p.width - w) / 2.0);
    v.xf.y = std::round(t.caption_place == 1 ? margin : p.height - h - margin);
    return v;
}

void text_size(const TextStyle &style, double scale, int &w, int &h) {
    Geometry g = measure(style, scale);
    w = g.w;
    h = g.h;
    pango_font_description_free(g.desc);
}

TextStyle framed_text(const TextStyle &style, int frame_width) {
    TextStyle s = style;
    if (s.even_lines || frame_width <= 0)
        return s;
    // Leave room for the box, accent bar, outline and shadow so the drawn
    // title stays inside the frame. A saved wrap is kept unless it would
    // push the box past the picture edge.
    const int chrome = (s.box ? s.padding * 2 + (s.accent ? 8 : 0) : 0) +
                       int(std::ceil(std::max(0.0, s.outline_width) + (s.shadow ? 2.0 : 0.0))) * 2 + 8;
    const int fit = std::max(32, frame_width - std::max(8, chrome));
    const int preferred = std::max(32, int(std::lround(frame_width * 0.90)));
    if (s.wrap <= 0)
        s.wrap = std::min(fit, preferred);
    else
        s.wrap = std::min(s.wrap, fit);
    return s;
}

namespace {

std::string text_cache_key(const TextStyle &s, double scale) {
    char buf[256];
    std::snprintf(buf, sizeof buf, "%.4f|%.3f|%d%d%d|%08x%08x%.2f%d%d%08x%08x%d|%d%d|", scale, s.size, s.bold, s.italic,
                  s.align, s.color, s.outline, s.outline_width, s.shadow, s.box, s.box_color, s.accent, s.padding,
                  s.even_lines, s.wrap);
    return std::string(buf) + s.font + "|" + s.text;
}

struct TextCache {
    std::mutex mu;
    std::map<std::string, FramePtr> frames;
    std::list<std::string> order;
};

TextCache &text_cache() {
    static TextCache c;
    return c;
}

FramePtr render_text_uncached(const TextStyle &style, double scale);

}  // namespace

FramePtr render_text(const TextStyle &style, double scale) {
    const std::string key = text_cache_key(style, scale);
    {
        TextCache &c = text_cache();
        std::lock_guard<std::mutex> lock(c.mu);
        auto it = c.frames.find(key);
        if (it != c.frames.end())
            return ref_frame(it->second.get());
    }
    FramePtr made = render_text_uncached(style, scale);
    if (!made)
        return made;
    TextCache &c = text_cache();
    std::lock_guard<std::mutex> lock(c.mu);
    if (c.frames.size() >= 64) {
        c.frames.erase(c.order.front());
        c.order.pop_front();
    }
    c.frames[key] = ref_frame(made.get());
    c.order.push_back(key);
    return made;
}

namespace {

FramePtr render_text_uncached(const TextStyle &style, double scale) {
    Geometry g = measure(style, scale);
    // Freed on every path, including when surface_to_frame throws
    // (review-1 B6).
    std::unique_ptr<PangoFontDescription, void (*)(PangoFontDescription *)> desc_guard(g.desc,
                                                                                    pango_font_description_free);
    std::unique_ptr<cairo_surface_t, void (*)(cairo_surface_t *)> s_guard(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, g.w, g.h), cairo_surface_destroy);
    cairo_surface_t *s = s_guard.get();
    std::unique_ptr<cairo_t, void (*)(cairo_t *)> cr_guard(cairo_create(s), cairo_destroy);
    cairo_t *cr = cr_guard.get();
    if (style.box) {
        rounded(cr, 0, 0, g.w, g.h, std::max(2.0, 6 * scale));
        set_argb(cr, style.box_color);
        cairo_fill(cr);
        if (style.accent) {
            cairo_rectangle(cr, 0, 0, g.bar, g.h);
            set_argb(cr, style.accent);
            cairo_fill(cr);
        }
    }
    std::unique_ptr<PangoLayout, void (*)(gpointer)> draw_guard(pango_cairo_create_layout(cr), g_object_unref);
    PangoLayout *draw = draw_guard.get();
    setup_layout(draw, style, g);
    const double extra = std::ceil(g.outline + g.shadow) + 2;
    const double x = g.bar + g.pad + extra, y = g.pad + extra;
    if (style.shadow) {
        cairo_move_to(cr, x + g.shadow, y + g.shadow);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
        pango_cairo_show_layout(cr, draw);
    }
    if (g.outline > 0.05) {
        cairo_move_to(cr, x, y);
        pango_cairo_layout_path(cr, draw);
        set_argb(cr, style.outline);
        cairo_set_line_width(cr, 2 * g.outline);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_stroke(cr);
    }
    cairo_move_to(cr, x, y);
    set_argb(cr, style.color);
    pango_cairo_show_layout(cr, draw);

    cairo_surface_flush(s);
    return surface_to_frame(s);
}

}  // namespace

}  // namespace lve
