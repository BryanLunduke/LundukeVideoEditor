// SPDX-License-Identifier: GPL-3.0-or-later
#include "scopes_window.hpp"

#include "theme.hpp"

#include <cmath>
#include <cstring>

using namespace lve;

namespace {

ScopeKind kind_of(const std::string &id) {
    return id == "parade" ? ScopeKind::Parade
           : id == "vector" ? ScopeKind::Vectorscope
           : id == "histogram" ? ScopeKind::Histogram
                              : ScopeKind::Waveform;
}

std::string minus(const std::string &s) {
    std::string out;
    for (char c : s)
        out += c == '-' ? std::string("\u2212") : std::string(1, c);
    return out;
}

}  // namespace

ScopesWindow::~ScopesWindow() { tick_.disconnect(); }

ScopesWindow::ScopesWindow(Gtk::Window &parent) : Gtk::Window(Gtk::WINDOW_TOPLEVEL) {
    set_title("Scopes");
    set_transient_for(parent);
    set_type_hint(Gdk::WINDOW_TYPE_HINT_UTILITY);
    set_default_size(560, 520);
    get_style_context()->add_class("lve-scopes");

    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    box->set_border_width(12);
    auto *head = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    kind_.add_item("waveform", "Waveform", "Luma waveform (0\u2013100 IRE)");
    kind_.add_item("parade", "Parade", "Red, green and blue waveforms side by side");
    kind_.add_item("vector", "Vectorscope", "Hue and saturation; the line is the skin-tone line");
    kind_.add_item("histogram", "Histogram", "Red, green and blue levels");
    kind_.set_active("waveform");
    kind_.signal_changed.connect([this](const std::string &) { rerender(); });
    head->pack_start(kind_, Gtk::PACK_SHRINK);
    box->pack_start(*head, Gtk::PACK_SHRINK);

    scope_.set_size_request(400, 240);
    scope_.signal_draw().connect(sigc::mem_fun(*this, &ScopesWindow::draw_scope));
    box->pack_start(scope_, Gtk::PACK_EXPAND_WIDGET);

    // Exposure overlays on the preview picture.
    auto *ov = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    ov->pack_start(*cap_label("PICTURE OVERLAY"), Gtk::PACK_SHRINK);
    overlay_.append("off", "None");
    overlay_.append("zebra", "Zebras");
    overlay_.append("false", "False colour");
    overlay_.set_active_id("off");
    for (const char *lv : {"100", "95", "90", "80", "70"})
        zebra_level_.append(lv, std::string("at ") + lv + " IRE");
    zebra_level_.set_active_id("95");
    zebra_level_.set_tooltip_text("Stripes over everything at or above this level");
    auto emit = [this] {
        zebra_level_.set_sensitive(overlay_.get_active_id() == "zebra");
        signal_overlay.emit(overlay_.get_active_id(), std::atof(zebra_level_.get_active_id().c_str()));
    };
    overlay_.signal_changed().connect(emit);
    zebra_level_.signal_changed().connect(emit);
    zebra_level_.set_sensitive(false);
    ov->pack_start(overlay_, Gtk::PACK_SHRINK);
    ov->pack_start(zebra_level_, Gtk::PACK_SHRINK);
    box->pack_start(*ov, Gtk::PACK_SHRINK);

    // Loudness.
    auto *lh = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    lh->pack_start(*cap_label("LOUDNESS (EBU R128, WHILE PLAYING)"), Gtk::PACK_SHRINK);
    int nt = 0;
    const LoudnessTarget *t = loudness_targets(nt);
    for (int i = 0; i < nt; ++i)
        target_.append(std::to_string(int(t[i].lufs)), t[i].label);
    target_.set_active_id("-14");
    target_.set_tooltip_text("The target line on the meter");
    target_.signal_changed().connect([this] { meter_.queue_draw(); });
    lh->pack_end(target_, Gtk::PACK_SHRINK);
    auto *reset = Gtk::manage(new Gtk::Button("Reset"));
    reset->get_style_context()->add_class("flat");
    reset->set_tooltip_text("Start the integrated measurement again");
    reset->signal_clicked().connect([this] {
        if (on_reset_loudness)
            on_reset_loudness();
    });
    lh->pack_end(*reset, Gtk::PACK_SHRINK);
    box->pack_start(*lh, Gtk::PACK_SHRINK);
    meter_.set_size_request(-1, 58);
    meter_.signal_draw().connect(sigc::mem_fun(*this, &ScopesWindow::draw_loudness));
    box->pack_start(meter_, Gtk::PACK_SHRINK);
    numbers_.set_xalign(0);
    numbers_.get_style_context()->add_class("num");
    numbers_.get_style_context()->add_class("dim");
    box->pack_start(numbers_, Gtk::PACK_SHRINK);

    add(*box);
    show_all_children();
    tick_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &ScopesWindow::tick), 100);
}

void ScopesWindow::set_kind(const std::string &id) {
    kind_.set_active(id);
    rerender();
}

void ScopesWindow::show_picture(const AVFrame *f) {
    if (!get_visible() || !f || f->format != AV_PIX_FMT_RGBA)
        return;
    const gint64 now = g_get_monotonic_time();
    if (now - last_render_ < 50000) {  // ~20 per second is plenty
        // Keep the newest for the next tick.
        last_.reset(av_frame_clone(f));
        dirty_ = true;
        return;
    }
    last_.reset(av_frame_clone(f));
    rerender();
}

void ScopesWindow::rerender() {
    dirty_ = false;
    last_render_ = g_get_monotonic_time();
    if (!last_)
        return;
    const int w = std::max(64, scope_.get_allocated_width() - 40), h = std::max(64, scope_.get_allocated_height() - 16);
    const ScopeKind k = kind_of(kind_.active());
    const int side = std::min(w, h);
    render_scope(last_.get(), k, k == ScopeKind::Vectorscope ? side : w, k == ScopeKind::Vectorscope ? side : h, image_);
    scope_.queue_draw();
}

bool ScopesWindow::tick() {
    if (!get_visible())
        return true;
    if (dirty_)
        rerender();
    if (loudness_source) {
        const Loudness next = loudness_source();
        const bool changed = next.valid != loud_.valid || next.momentary != loud_.momentary ||
                             next.short_term != loud_.short_term || next.integrated != loud_.integrated ||
                             next.range != loud_.range || next.true_peak != loud_.true_peak;
        if (!changed)
            return true;
        loud_ = next;
        meter_.queue_draw();
        char buf[200];
        if (loud_.valid)
            std::snprintf(buf, sizeof buf, "Momentary %.1f   Short-term %.1f   Integrated %.1f LUFS   LRA %.1f LU   True peak %.1f dBTP",
                          loud_.momentary, loud_.short_term, loud_.integrated, loud_.range,
                          loud_.true_peak < -143 ? -144.0 : loud_.true_peak);
        else
            std::snprintf(buf, sizeof buf, "Play the timeline to measure it.");
        numbers_.set_text(minus(buf));
    }
    return true;
}

bool ScopesWindow::draw_scope(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int aw = scope_.get_allocated_width(), ah = scope_.get_allocated_height();
    theme::rounded_rect(cr, 0, 0, aw, ah, 8);
    cr->set_source_rgb(theme::kMonitorBg.r, theme::kMonitorBg.g, theme::kMonitorBg.b);
    cr->fill();
    const ScopeKind k = kind_of(kind_.active());
    const int iw = image_.width, ih = image_.height;
    const double ox = k == ScopeKind::Vectorscope ? (aw - iw) / 2.0 : 32, oy = 8;
    // Graticule.
    cr->set_line_width(1);
    cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_NORMAL);
    cr->set_font_size(9);
    if (k == ScopeKind::Waveform || k == ScopeKind::Parade) {
        for (int ire : {0, 10, 25, 50, 75, 90, 100}) {
            const double y = oy + (ih - 1) - ire * (ih - 1) / 100.0 + 0.5;
            cr->set_source_rgba(1, 1, 1, ire == 0 || ire == 100 ? 0.22 : 0.09);
            cr->move_to(ox, y);
            cr->line_to(ox + iw, y);
            cr->stroke();
            cr->set_source_rgba(1, 1, 1, 0.45);
            cr->move_to(4, y + 3);
            cr->show_text(std::to_string(ire));
        }
        if (k == ScopeKind::Parade)
            for (int c = 1; c < 3; ++c) {
                cr->set_source_rgba(1, 1, 1, 0.12);
                cr->move_to(ox + c * iw / 3.0 + 0.5, oy);
                cr->line_to(ox + c * iw / 3.0 + 0.5, oy + ih);
                cr->stroke();
            }
    } else if (k == ScopeKind::Vectorscope && iw > 0) {
        const double cx = ox + (iw - 1) / 2.0, cy = oy + (ih - 1) / 2.0, sc = (iw / 2.0 - 4) / 128.0;
        cr->set_source_rgba(1, 1, 1, 0.12);
        for (double r : {0.25, 0.5, 0.75, 1.0}) {
            cr->arc(cx, cy, r * 128 * sc, 0, 2 * M_PI);
            cr->stroke();
        }
        // 75% colour-bar targets.
        struct T {
            const char *n;
            int r, g, b;
        };
        const T targets[] = {{"R", 191, 0, 0}, {"Mg", 191, 0, 191}, {"B", 0, 0, 191},
                             {"Cy", 0, 191, 191}, {"G", 0, 191, 0}, {"Yl", 191, 191, 0}};
        for (const T &t : targets) {
            double cb, cr2;
            chroma709(t.r, t.g, t.b, cb, cr2);
            const double x = cx + cb * sc, y = cy - cr2 * sc;
            cr->set_source_rgba(1, 1, 1, 0.35);
            cr->rectangle(x - 4, y - 4, 8, 8);
            cr->stroke();
            cr->move_to(x + 6, y + 3);
            cr->show_text(t.n);
        }
        // Skin-tone line (about 123 degrees).
        cr->set_source_rgba(0.95, 0.7, 0.5, 0.35);
        cr->move_to(cx, cy);
        const double a = 123.0 * M_PI / 180.0;
        cr->line_to(cx + std::cos(a) * 128 * sc, cy - std::sin(a) * 128 * sc);
        cr->stroke();
    }
    if (iw > 0 && ih > 0 && !image_.pixels.empty()) {
        auto surf = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, iw, ih);
        surf->flush();
        unsigned char *d = surf->get_data();
        const int stride = surf->get_stride();
        for (int y = 0; y < ih; ++y)
            std::memcpy(d + std::ptrdiff_t(y) * stride, &image_.pixels[std::size_t(y) * iw], std::size_t(iw) * 4);
        surf->mark_dirty();
        cr->set_source(surf, ox, oy);
        cr->paint();
    }
    if (!last_) {
        cr->set_source_rgba(1, 1, 1, 0.5);
        cr->set_font_size(11);
        cr->move_to(aw / 2.0 - 90, ah / 2.0);
        cr->show_text("The preview picture shows here.");
    }
    return true;
}

bool ScopesWindow::draw_loudness(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int aw = meter_.get_allocated_width();
    theme::rounded_rect(cr, 0, 0, aw, 58, 8);
    cr->set_source_rgb(theme::kMonitorBg.r, theme::kMonitorBg.g, theme::kMonitorBg.b);
    cr->fill();
    // Scale -50 .. 0 LUFS across.
    const double x0 = 84, x1 = aw - 14;
    auto xof = [&](double lufs) { return x0 + (std::clamp(lufs, -50.0, 0.0) + 50.0) / 50.0 * (x1 - x0); };
    const double target = std::atof(target_.get_active_id().c_str());
    cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_NORMAL);
    cr->set_font_size(9);
    auto bar = [&](double y, const char *name, double v) {
        cr->set_source_rgba(1, 1, 1, 0.55);
        cr->move_to(10, y + 9);
        cr->show_text(name);
        theme::rounded_rect(cr, x0, y, x1 - x0, 11, 3);
        cr->set_source_rgba(1, 1, 1, 0.07);
        cr->fill();
        if (!loud_.valid || v <= -69)
            return;
        const double over = v - target;
        theme::Rgb c = over > 1 ? theme::Rgb{0.98, 0.3, 0.25} : over > -1 ? theme::kAccentHi : theme::Rgb{0.40, 0.62, 0.90};
        theme::rounded_rect(cr, x0, y, xof(v) - x0, 11, 3);
        cr->set_source_rgba(c.r, c.g, c.b, 0.9);
        cr->fill();
    };
    bar(8, "Momentary", loud_.momentary);
    bar(24, "Short-term", loud_.short_term);
    bar(40, "Integrated", loud_.integrated);
    // Target line and the scale.
    cr->set_source_rgba(1, 1, 1, 0.8);
    cr->set_line_width(1.5);
    cr->move_to(xof(target), 4);
    cr->line_to(xof(target), 54);
    cr->stroke();
    cr->set_source_rgba(1, 1, 1, 0.3);
    for (int v = -50; v <= 0; v += 10) {
        cr->move_to(xof(v) + 0.5, 52);
        cr->line_to(xof(v) + 0.5, 56);
        cr->stroke();
    }
    return true;
}

bool ScopesWindow::on_key_press_event(GdkEventKey *e) {
    if (e->keyval == GDK_KEY_Escape) {
        hide();
        return true;
    }
    return Gtk::Window::on_key_press_event(e);
}
