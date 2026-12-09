// SPDX-License-Identifier: GPL-3.0-or-later

#include "overlay_render.hpp"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>
#include <cstring>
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
            for (int c = 0; c < 3; ++c)
                out[4 * x + c] = static_cast<unsigned char>(std::min(255u, (in[4 * x + c] * 255u + a / 2) / a));
            out[4 * x + 3] = static_cast<unsigned char>(a);
        }
    }
    return f;
}

}  // namespace

std::string text_markup(const TextStyle &style) {
    gchar *title = g_markup_escape_text(style.text.c_str(), -1);
    std::string m = std::string("<span weight=\"bold\">") + title + "</span>";
    g_free(title);
    if (!style.subtitle.empty()) {
        gchar *sub = g_markup_escape_text(style.subtitle.c_str(), -1);
        m += std::string("\n<span size=\"68%\" foreground=\"#dfe6ee\">") + sub + "</span>";
        g_free(sub);
    }
    return m;
}

FramePtr render_text(const TextStyle &style, double scale) {
    // Measure first.
    cairo_surface_t *probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *pcr = cairo_create(probe);
    PangoLayout *layout = pango_cairo_create_layout(pcr);
    PangoFontDescription *desc = pango_font_description_from_string(style.font.c_str());
    const int size = pango_font_description_get_size(desc);
    pango_font_description_set_size(desc, std::max(1, int(std::lround(size * scale))));
    pango_layout_set_font_description(layout, desc);
    const std::string markup = text_markup(style);
    pango_layout_set_markup(layout, markup.c_str(), -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);

    const double pad = style.padding * scale;
    const double bar = style.accent ? std::max(2.0, 8 * scale) : 0.0;
    const int w = std::max(2, int(std::ceil(tw + 2 * pad + bar)) + 4);
    const int h = std::max(2, int(std::ceil(th + 2 * pad)) + 4);

    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(s);
    if (style.box) {
        rounded(cr, 0, 0, w, h, std::max(2.0, 6 * scale));
        set_argb(cr, style.box_color);
        cairo_fill(cr);
    }
    if (style.accent) {
        cairo_rectangle(cr, 0, 0, bar, h);
        set_argb(cr, style.accent);
        cairo_fill(cr);
    }
    PangoLayout *draw = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(draw, desc);
    pango_layout_set_markup(draw, markup.c_str(), -1);
    // Soft shadow, then the text.
    cairo_move_to(cr, bar + pad + 2 * scale, pad + 2 * scale);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
    pango_cairo_show_layout(cr, draw);
    cairo_move_to(cr, bar + pad, pad);
    set_argb(cr, style.color);
    pango_cairo_show_layout(cr, draw);

    FramePtr f = surface_to_frame(s);
    g_object_unref(draw);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
    g_object_unref(layout);
    pango_font_description_free(desc);
    cairo_destroy(pcr);
    cairo_surface_destroy(probe);
    return f;
}

FramePtr render_image(const std::string &png_path, double scale) {
    cairo_surface_t *img = cairo_image_surface_create_from_png(png_path.c_str());
    if (cairo_surface_status(img) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(img);
        throw AvError("cannot read image " + png_path);
    }
    const int iw = cairo_image_surface_get_width(img);
    const int ih = cairo_image_surface_get_height(img);
    const int w = std::max(1, int(std::lround(iw * scale)));
    const int h = std::max(1, int(std::lround(ih * scale)));
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(s);
    cairo_scale(cr, double(w) / iw, double(h) / ih);
    cairo_set_source_surface(cr, img, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    FramePtr f = surface_to_frame(s);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
    cairo_surface_destroy(img);
    return f;
}

}  // namespace lve
