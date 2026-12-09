// SPDX-License-Identifier: GPL-3.0-or-later

#include "timeline_view.hpp"

#include "../engine/effects.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace lve;

namespace {

constexpr int kRuler = 24;
constexpr int kHeaderWidth = 178;
constexpr int kEdge = 6;  // pixels that grab a clip edge
constexpr double kSnapPx = 8;

int row_height(TrackKind k) {
    switch (k) {
    case TrackKind::Video:
        return 58;
    case TrackKind::Overlay:
        return 34;
    case TrackKind::Audio:
        return 50;
    }
    return 50;
}

struct Rgb {
    double r, g, b;
};

Rgb clip_color(const Track &t, const Clip &c, int audio_index) {
    if (c.kind == ClipKind::Text)
        return {0.88, 0.62, 0.20};
    if (c.kind == ClipKind::Image)
        return {0.20, 0.55, 0.53};
    if (t.kind == TrackKind::Audio) {
        static const Rgb list[] = {{0.27, 0.58, 0.33}, {0.45, 0.33, 0.66}, {0.20, 0.52, 0.60}, {0.62, 0.45, 0.22}};
        return list[audio_index % 4];
    }
    return {0.24, 0.43, 0.65};
}

void rounded_rect(const Cairo::RefPtr<Cairo::Context> &cr, double x, double y, double w, double h, double r) {
    r = std::min({r, w / 2, h / 2});
    cr->begin_new_sub_path();
    cr->arc(x + w - r, y + r, r, -M_PI / 2, 0);
    cr->arc(x + w - r, y + h - r, r, 0, M_PI / 2);
    cr->arc(x + r, y + h - r, r, M_PI / 2, M_PI);
    cr->arc(x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cr->close_path();
}

std::string tick_label(double secs) {
    char buf[32];
    const int s = int(std::floor(secs + 1e-6));
    const int frac = int(std::lround((secs - s) * 100));
    if (frac > 0 && frac < 100)
        std::snprintf(buf, sizeof buf, "%d:%02d.%02d", s / 60, s % 60, frac);
    else
        std::snprintf(buf, sizeof buf, "%d:%02d", s / 60, s % 60);
    return buf;
}

}  // namespace

TimelineView::TimelineView(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL), editor_(editor) {
    vscroll_.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    get_style_context()->add_class("lve-timeline");
    hadj_ = Gtk::Adjustment::create(0, 0, 60, 1, 10, 10);
    hscroll_.set_orientation(Gtk::ORIENTATION_HORIZONTAL);
    hscroll_.set_adjustment(hadj_);
    hadj_->signal_value_changed().connect([this] { canvas_.queue_draw(); });

    time_label_.set_size_request(kHeaderWidth, kRuler);
    time_label_.set_xalign(0.1);
    time_label_.get_style_context()->add_class("lve-timecode-small");
    headers_.get_style_context()->add_class("lve-track-headers");
    headers_.pack_start(time_label_, Gtk::PACK_SHRINK);

    canvas_.set_can_focus(true);
    canvas_.add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK |
                       Gdk::SCROLL_MASK | Gdk::SMOOTH_SCROLL_MASK | Gdk::LEAVE_NOTIFY_MASK);
    canvas_.signal_draw().connect(sigc::mem_fun(*this, &TimelineView::on_draw_canvas));
    canvas_.signal_button_press_event().connect(sigc::mem_fun(*this, &TimelineView::on_press));
    canvas_.signal_button_release_event().connect(sigc::mem_fun(*this, &TimelineView::on_release));
    canvas_.signal_motion_notify_event().connect(sigc::mem_fun(*this, &TimelineView::on_motion));
    canvas_.signal_scroll_event().connect(sigc::mem_fun(*this, &TimelineView::on_scroll));
    canvas_.signal_leave_notify_event().connect(sigc::mem_fun(*this, &TimelineView::on_leave));
    canvas_.signal_size_allocate().connect([this](Gtk::Allocation &) { update_scroll(); });

    std::vector<Gtk::TargetEntry> targets = {Gtk::TargetEntry(kMediaTarget, Gtk::TARGET_SAME_APP, 1),
                                             Gtk::TargetEntry("text/uri-list", Gtk::TargetFlags(0), 2)};
    canvas_.drag_dest_set(targets, Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    canvas_.signal_drag_data_received().connect(sigc::mem_fun(*this, &TimelineView::on_drop));
    canvas_.signal_drag_motion().connect(sigc::mem_fun(*this, &TimelineView::on_drag_motion_canvas), false);
    canvas_.signal_drag_leave().connect([this](const Glib::RefPtr<Gdk::DragContext> &, guint) {
        drop_time_ = -1;
        canvas_.queue_draw();
    });

    right_.pack_start(canvas_, Gtk::PACK_EXPAND_WIDGET);
    outer_.pack_start(headers_, Gtk::PACK_SHRINK);
    outer_.pack_start(right_, Gtk::PACK_EXPAND_WIDGET);
    vscroll_.add(outer_);
    canvas_.signal_size_allocate().connect([this](Gtk::Allocation &a) {
        if (fit_pending_ && a.get_width() > 1)
            Glib::signal_idle().connect_once([this] { zoom_to_fit(); });
    });
    hspacer_.set_size_request(kHeaderWidth, -1);
    hbar_.pack_start(hspacer_, Gtk::PACK_SHRINK);
    hbar_.pack_start(hscroll_, Gtk::PACK_EXPAND_WIDGET);
    pack_start(vscroll_, Gtk::PACK_EXPAND_WIDGET);
    pack_start(hbar_, Gtk::PACK_SHRINK);

    changed_conn_ = editor_.signal_changed.connect([this] { refresh(); });
    selection_conn_ = editor_.signal_selection.connect([this] { canvas_.queue_draw(); });
    playhead_conn_ = editor_.signal_playhead.connect([this](bool from_preview) {
        if (from_preview)
            ensure_visible(editor_.playhead());
        time_label_.set_text("  " + format_time(editor_.playhead(), editor_.project.fps()));
        canvas_.queue_draw();
    });
    media_conn_ = editor_.signal_media.connect([this] {
        thumbs_.clear();
        peaks_.clear();
        canvas_.queue_draw();
    });
    refresh();
}

TimelineView::~TimelineView() {
    changed_conn_.disconnect();
    selection_conn_.disconnect();
    playhead_conn_.disconnect();
    media_conn_.disconnect();
}

void TimelineView::set_tool(Tool t) {
    tool_ = t;
    canvas_.queue_draw();
    if (auto win = canvas_.get_window()) {
        if (t == Tool::Razor)
            win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), "crosshair"));
        else
            win->set_cursor();
    }
}

double TimelineView::x_of(Micros t) const { return (double(t) / kSecond - hadj_->get_value()) * pps_; }

Micros TimelineView::time_at(double x) const {
    return Micros((x / pps_ + hadj_->get_value()) * kSecond);
}

void TimelineView::update_scroll() {
    const double view = std::max(1.0, canvas_.get_allocated_width() / pps_);
    const double total = std::max(double(editor_.project.duration()) / kSecond + view * 0.5, view);
    hadj_->configure(std::clamp(hadj_->get_value(), 0.0, std::max(0.0, total - view)), 0, total, view / 20, view * 0.9,
                     view);
}

void TimelineView::set_zoom(double pps, double anchor) {
    pps = std::clamp(pps, 1.0, 600.0);
    const double w = canvas_.get_allocated_width();
    if (anchor < 0)
        anchor = double(editor_.playhead()) / kSecond;
    const double anchor_x = (anchor - hadj_->get_value()) * pps_;
    pps_ = pps;
    update_scroll();
    double value = anchor - (anchor_x >= 0 && anchor_x <= w ? anchor_x : w / 2) / pps_;
    hadj_->set_value(std::max(0.0, value));
    canvas_.queue_draw();
    signal_zoom_changed.emit(pps_);
}

void TimelineView::zoom_to_fit() {
    if (canvas_.get_allocated_width() <= 1 || !canvas_.get_mapped()) {
        // Not laid out yet: fit once it has a width.
        fit_pending_ = true;
        return;
    }
    fit_pending_ = false;
    const double d = std::max(1.0, double(editor_.project.duration()) / kSecond);
    const double w = std::max(200, canvas_.get_allocated_width() - 20);
    pps_ = std::clamp(w / d, 1.0, 600.0);
    update_scroll();
    hadj_->set_value(0);
    canvas_.queue_draw();
    signal_zoom_changed.emit(pps_);
}

void TimelineView::ensure_visible(Micros t) {
    const double x = x_of(t);
    const double w = canvas_.get_allocated_width();
    if (w <= 0)
        return;
    if (x < 0 || x > w - 20) {
        update_scroll();
        hadj_->set_value(std::max(0.0, double(t) / kSecond - (w * 0.1) / pps_));
    }
}

void TimelineView::refresh() {
    layout();
    rebuild_headers();
    sync_headers();
    update_scroll();
    canvas_.queue_draw();
}

std::string TimelineView::short_name(const Track &t) const {
    int n = 0;
    for (const auto &x : editor_.project.tracks) {
        if (x.kind == t.kind)
            ++n;
        if (x.id == t.id)
            break;
    }
    const char *prefix = t.kind == TrackKind::Audio ? "A" : t.kind == TrackKind::Overlay ? "T" : "V";
    return prefix + std::to_string(n);
}

void TimelineView::layout() {
    rows_.clear();
    const Project &p = editor_.project;
    int y = kRuler;
    // Picture tracks top-down (the top layer first), then audio.
    for (auto it = p.tracks.rbegin(); it != p.tracks.rend(); ++it) {
        if (!it->picture())
            continue;
        rows_.push_back({it->id, y, row_height(it->kind), short_name(*it)});
        y += row_height(it->kind);
    }
    for (const auto &t : p.tracks) {
        if (t.picture())
            continue;
        rows_.push_back({t.id, y, row_height(t.kind), short_name(t)});
        y += row_height(t.kind);
    }
    canvas_.set_size_request(400, y + 4);
}

const TimelineView::Row *TimelineView::row_at(int y) const {
    for (const auto &r : rows_)
        if (y >= r.y && y < r.y + r.h)
            return &r;
    return nullptr;
}

const TimelineView::Row *TimelineView::row_of(int track) const {
    for (const auto &r : rows_)
        if (r.track == track)
            return &r;
    return nullptr;
}

void TimelineView::rebuild_headers() {
    std::string sig;
    for (const auto &r : rows_)
        sig += std::to_string(r.track) + ":" + r.short_name + ",";
    if (sig == header_signature_)
        return;
    header_signature_ = sig;
    for (auto *child : headers_.get_children())
        if (child != &time_label_)
            headers_.remove(*child);
    header_widgets_.clear();
    header_owned_.clear();

    for (const auto &r : rows_) {
        const Track *t = editor_.project.track(r.track);
        if (!t)
            continue;
        auto row = std::make_unique<Gtk::Box>(Gtk::ORIENTATION_HORIZONTAL, 2);
        row->set_size_request(kHeaderWidth, r.h);
        row->get_style_context()->add_class("lve-track-header");
        row->get_style_context()->add_class(t->kind == TrackKind::Audio     ? "audio"
                                            : t->kind == TrackKind::Overlay ? "overlay"
                                                                            : "video");
        HeaderWidgets hw;
        hw.track = t->id;
        auto *bar = Gtk::manage(new Gtk::DrawingArea());
        bar->set_size_request(4, -1);
        const TrackKind kind = t->kind;
        const int index = [&] {
            int i = 0;
            for (const auto &x : editor_.project.tracks) {
                if (x.id == t->id)
                    break;
                i += x.kind == TrackKind::Audio;
            }
            return i;
        }();
        bar->signal_draw().connect([kind, index](const Cairo::RefPtr<Cairo::Context> &cr) {
            Track tt;
            tt.kind = kind;
            Clip cc;
            cc.kind = kind == TrackKind::Overlay ? ClipKind::Text : ClipKind::Media;
            const Rgb c = clip_color(tt, cc, index);
            cr->set_source_rgb(c.r, c.g, c.b);
            cr->paint();
            return true;
        });
        row->pack_start(*bar, Gtk::PACK_SHRINK);
        hw.title = Gtk::manage(new Gtk::Label());
        hw.title->set_xalign(0);
        hw.title->set_ellipsize(Pango::ELLIPSIZE_END);
        hw.title->set_width_chars(8);
        hw.title->set_max_width_chars(10);
        row->pack_start(*hw.title, Gtk::PACK_EXPAND_WIDGET, 4);
        const int tid = t->id;
        auto toggle = [&](const char *icon, const char *fallback, const char *tip) {
            auto *b = Gtk::manage(new Gtk::ToggleButton());
            set_button_icon(*b, icon, fallback);
            b->set_tooltip_text(tip);
            b->set_relief(Gtk::RELIEF_NORMAL);
            b->set_valign(Gtk::ALIGN_CENTER);
            b->set_focus_on_click(false);
            b->get_style_context()->add_class("lve-track-button");
            return b;
        };
        if (t->kind == TrackKind::Audio) {
            hw.mute = toggle("", "M", "Mute this track");
            hw.solo = toggle("", "S", "Solo: hear only the soloed tracks");
            hw.volume = Gtk::manage(new Gtk::Scale(Gtk::ORIENTATION_HORIZONTAL));
            hw.volume->set_range(0, 2);
            hw.volume->set_increments(0.05, 0.1);
            hw.volume->set_draw_value(false);
            hw.volume->set_size_request(44, -1);
            hw.volume->set_valign(Gtk::ALIGN_CENTER);
            hw.volume->set_tooltip_text("Track volume");
            hw.volume->add_mark(1.0, Gtk::POS_BOTTOM, "");
            row->pack_start(*hw.volume, Gtk::PACK_SHRINK);
            row->pack_start(*hw.mute, Gtk::PACK_SHRINK);
            row->pack_start(*hw.solo, Gtk::PACK_SHRINK);
            hw.mute->signal_toggled().connect([this, tid, b = hw.mute] {
                if (syncing_)
                    return;
                editor_.edit(b->get_active() ? "Mute track" : "Unmute track", [&](Project &p) {
                    p.track(tid)->muted = b->get_active();
                    return true;
                });
            });
            hw.solo->signal_toggled().connect([this, tid, b = hw.solo] {
                if (syncing_)
                    return;
                editor_.edit("Solo track", [&](Project &p) {
                    p.track(tid)->solo = b->get_active();
                    return true;
                });
            });
            hw.volume->signal_button_press_event().connect(
                [this](GdkEventButton *) {
                    editor_.begin_drag("Track volume");
                    return false;
                },
                false);
            hw.volume->signal_button_release_event().connect(
                [this](GdkEventButton *) {
                    editor_.end_drag();
                    return false;
                },
                false);
            hw.volume->signal_value_changed().connect([this, tid, s = hw.volume] {
                if (syncing_)
                    return;
                const double v = s->get_value();
                editor_.edit("Track volume", [&](Project &p) {
                    p.track(tid)->volume = v;
                    return true;
                });
                char tip[64];
                std::snprintf(tip, sizeof tip, "Track volume %.0f %%", v * 100);
                signal_hint.emit(tip);
            });
        } else {
            hw.eye = toggle("view-reveal-symbolic", "\u25c9", "Show or hide this track");
            row->pack_start(*hw.eye, Gtk::PACK_SHRINK);
            hw.eye->signal_toggled().connect([this, tid, b = hw.eye] {
                if (syncing_)
                    return;
                editor_.edit(b->get_active() ? "Show track" : "Hide track", [&](Project &p) {
                    p.track(tid)->hidden = !b->get_active();
                    return true;
                });
            });
        }
        hw.lock = toggle("changes-prevent-symbolic", "L", "Lock: no edits on this track");
        row->pack_start(*hw.lock, Gtk::PACK_SHRINK);
        hw.lock->signal_toggled().connect([this, tid, b = hw.lock] {
            if (syncing_)
                return;
            editor_.edit(b->get_active() ? "Lock track" : "Unlock track", [&](Project &p) {
                p.track(tid)->locked = b->get_active();
                return true;
            });
        });
        headers_.pack_start(*row, Gtk::PACK_SHRINK);
        header_widgets_.push_back(hw);
        header_owned_.push_back(std::move(row));
    }
    headers_.show_all();
}

void TimelineView::sync_headers() {
    syncing_ = true;
    for (auto &hw : header_widgets_) {
        const Track *t = editor_.project.track(hw.track);
        if (!t)
            continue;
        const Row *r = row_of(t->id);
        const std::string name = Glib::Markup::escape_text(t->name);
        hw.title->set_markup("<b>" + (r ? r->short_name : std::string()) + "</b> <small>" + name + "</small>");
        hw.title->set_tooltip_text(t->name);
        if (hw.eye)
            hw.eye->set_active(!t->hidden);
        if (hw.lock)
            hw.lock->set_active(t->locked);
        if (hw.mute)
            hw.mute->set_active(t->muted);
        if (hw.solo)
            hw.solo->set_active(t->solo);
        if (hw.volume && !editor_.dragging())
            hw.volume->set_value(t->volume);
    }
    syncing_ = false;
}

int TimelineView::clip_at(double x, int y, int *edge) const {
    const Row *r = row_at(y);
    if (edge)
        *edge = 0;
    if (!r)
        return 0;
    const Track *t = editor_.project.track(r->track);
    if (!t)
        return 0;
    for (const auto &c : t->clips) {
        const double x0 = x_of(c.start), x1 = x_of(c.end());
        if (x < x0 - 2 || x > x1 + 2)
            continue;
        if (edge) {
            const double grab = std::min<double>(kEdge, (x1 - x0) / 3);
            if (x - x0 <= grab)
                *edge = -1;
            else if (x1 - x <= grab)
                *edge = 1;
        }
        return c.id;
    }
    return 0;
}

Micros TimelineView::snap(Micros t, const std::vector<int> &exclude, bool *snapped) {
    if (snapped)
        *snapped = false;
    if (!snapping)
        return t;
    std::vector<Micros> pts = editor_.project.snap_points(exclude);
    pts.push_back(editor_.playhead());
    Micros best = t;
    double best_px = kSnapPx + 1;
    for (Micros p : pts) {
        const double d = std::fabs(double(p - t)) / kSecond * pps_;
        if (d < best_px) {
            best_px = d;
            best = p;
        }
    }
    if (best_px <= kSnapPx) {
        if (snapped)
            *snapped = true;
        return best;
    }
    return t;
}

Glib::RefPtr<Gdk::Pixbuf> TimelineView::thumbs_for(const std::string &path, ThumbStrip &info) {
    auto it = thumbs_.find(path);
    if (it != thumbs_.end()) {
        info = it->second.second;
        return it->second.first;
    }
    Glib::RefPtr<Gdk::Pixbuf> pb;
    ThumbStrip strip;
    if (editor_.analyzer.thumbs(path, strip)) {
        try {
            pb = Gdk::Pixbuf::create_from_file(strip.png);
        } catch (const Glib::Error &) {
            pb.reset();
        }
    }
    thumbs_[path] = {pb, strip};
    info = strip;
    return pb;
}

// ---------------------------------------------------------------- drawing

bool TimelineView::on_draw_canvas(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int w = canvas_.get_allocated_width();
    const int h = canvas_.get_allocated_height();
    const Project &p = editor_.project;
    cr->set_source_rgb(0.20, 0.22, 0.25);
    cr->paint();

    // Track backgrounds.
    int audio_index = 0;
    std::map<int, int> audio_of;
    for (const auto &t : p.tracks)
        if (t.kind == TrackKind::Audio)
            audio_of[t.id] = audio_index++;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const Row &r = rows_[i];
        const Track *t = p.track(r.track);
        cr->set_source_rgb(i % 2 ? 0.235 : 0.215, i % 2 ? 0.255 : 0.235, i % 2 ? 0.285 : 0.265);
        cr->rectangle(0, r.y, w, r.h);
        cr->fill();
        cr->set_source_rgb(0.15, 0.16, 0.18);
        cr->rectangle(0, r.y + r.h - 1, w, 1);
        cr->fill();
        if (t && t->locked) {
            cr->save();
            cr->rectangle(0, r.y, w, r.h);
            cr->clip();
            cr->set_source_rgba(1, 1, 1, 0.05);
            cr->set_line_width(6);
            for (int x = -r.h; x < w; x += 18) {
                cr->move_to(x, r.y + r.h);
                cr->line_to(x + r.h, r.y);
            }
            cr->stroke();
            cr->restore();
        }
    }

    // Clips.
    for (const auto &r : rows_) {
        const Track *t = p.track(r.track);
        if (!t)
            continue;
        cr->save();
        cr->rectangle(0, r.y, w, r.h);
        cr->clip();
        for (const auto &c : t->clips) {
            if (x_of(c.end()) < -2 || x_of(c.start) > w + 2)
                continue;
            draw_clip(cr, *t, c, r, audio_of.count(t->id) ? audio_of[t->id] : 0);
        }
        if (t->hidden || (t->kind == TrackKind::Audio && !p.audible(*t))) {
            cr->set_source_rgba(0.1, 0.1, 0.12, 0.55);
            cr->rectangle(0, r.y, w, r.h);
            cr->fill();
        }
        cr->restore();
    }

    // Drop preview.
    if (drop_time_ >= 0) {
        const Row *r = row_of(drop_track_);
        const double x = x_of(drop_time_);
        cr->set_source_rgba(1, 1, 1, 0.8);
        cr->set_line_width(2);
        cr->move_to(x, r ? r->y : kRuler);
        cr->line_to(x, r ? r->y + r->h : h);
        cr->stroke();
    }

    // Markers.
    for (const auto &m : p.markers) {
        const double x = std::floor(x_of(m.time)) + 0.5;
        if (x < -10 || x > w + 10)
            continue;
        cr->set_source_rgba(0.98, 0.78, 0.18, 0.45);
        cr->set_line_width(1);
        std::vector<double> dash = {3, 3};
        cr->set_dash(dash, 0);
        cr->move_to(x, kRuler);
        cr->line_to(x, h);
        cr->stroke();
        cr->unset_dash();
    }

    draw_ruler(cr, w);

    // Snap guide.
    if (snap_guide_ >= 0) {
        const double x = std::floor(x_of(snap_guide_)) + 0.5;
        cr->set_source_rgb(0.85, 0.35, 0.95);
        cr->set_line_width(1);
        std::vector<double> dash = {4, 3};
        cr->set_dash(dash, 0);
        cr->move_to(x, kRuler);
        cr->line_to(x, h);
        cr->stroke();
        cr->unset_dash();
        if (!snap_label_.empty()) {
            auto layout = canvas_.create_pango_layout(snap_label_);
            Pango::FontDescription fd("Sans Bold 8");
            layout->set_font_description(fd);
            int tw, th;
            layout->get_pixel_size(tw, th);
            rounded_rect(cr, x + 4, kRuler + 3, tw + 10, th + 4, 3);
            cr->set_source_rgba(0.12, 0.12, 0.14, 0.92);
            cr->fill();
            cr->set_source_rgb(1, 1, 1);
            cr->move_to(x + 9, kRuler + 5);
            layout->show_in_cairo_context(cr);
        }
    }

    // Playhead.
    const double px = std::floor(x_of(editor_.playhead())) + 0.5;
    cr->set_source_rgb(0.92, 0.26, 0.21);
    cr->set_line_width(1.5);
    cr->move_to(px, kRuler - 6);
    cr->line_to(px, h);
    cr->stroke();
    cr->move_to(px - 6, 2);
    cr->line_to(px + 6, 2);
    cr->line_to(px + 6, kRuler - 10);
    cr->line_to(px, kRuler - 4);
    cr->line_to(px - 6, kRuler - 10);
    cr->close_path();
    cr->fill();

    // Razor hint.
    if (tool_ == Tool::Razor && hover_clip_) {
        const double x = std::floor(x_of(pointer_time_)) + 0.5;
        if (const Track *t = p.track_of(hover_clip_))
            if (const Row *r = row_of(t->id)) {
                cr->set_source_rgb(1, 1, 1);
                cr->set_line_width(1);
                cr->move_to(x, r->y);
                cr->line_to(x, r->y + r->h);
                cr->stroke();
            }
    }
    return true;
}

void TimelineView::draw_ruler(const Cairo::RefPtr<Cairo::Context> &cr, int w) {
    const Project &p = editor_.project;
    cr->set_source_rgb(0.86, 0.87, 0.89);
    cr->rectangle(0, 0, w, kRuler);
    cr->fill();
    // In/out range.
    if (p.in_point >= 0 || p.out_point >= 0) {
        const double a = x_of(std::max<Micros>(0, p.in_point));
        const double b = x_of(p.out_point >= 0 ? p.out_point : p.duration());
        cr->set_source_rgba(0.24, 0.43, 0.65, 0.35);
        cr->rectangle(a, 0, std::max(1.0, b - a), kRuler);
        cr->fill();
    }
    // Ticks: pick a step that leaves ~80 px between labels.
    static const double steps[] = {1.0 / 30, 0.1, 0.25, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600};
    double step = steps[sizeof steps / sizeof steps[0] - 1];
    for (double s : steps)
        if (s * pps_ >= 80) {
            step = s;
            break;
        }
    const double start = std::floor(hadj_->get_value() / step) * step;
    Pango::FontDescription fd("Sans 8");
    for (double s = start; (s - hadj_->get_value()) * pps_ < w; s += step) {
        const double x = std::floor((s - hadj_->get_value()) * pps_) + 0.5;
        cr->set_source_rgb(0.35, 0.37, 0.40);
        cr->set_line_width(1);
        cr->move_to(x, kRuler - 9);
        cr->line_to(x, kRuler);
        cr->stroke();
        for (int k = 1; k < 5; ++k) {
            const double xm = std::floor(x + k * step * pps_ / 5) + 0.5;
            cr->move_to(xm, kRuler - 4);
            cr->line_to(xm, kRuler);
        }
        cr->stroke();
        auto layout = canvas_.create_pango_layout(tick_label(s));
        layout->set_font_description(fd);
        cr->move_to(x + 3, 2);
        cr->set_source_rgb(0.25, 0.26, 0.28);
        layout->show_in_cairo_context(cr);
    }
    // Marker flags.
    for (const auto &m : p.markers) {
        const double x = std::floor(x_of(m.time)) + 0.5;
        cr->set_source_rgb(0.95, 0.70, 0.10);
        cr->move_to(x, kRuler);
        cr->line_to(x, kRuler - 12);
        cr->line_to(x + 8, kRuler - 9);
        cr->line_to(x, kRuler - 6);
        cr->close_path();
        cr->fill();
    }
    cr->set_source_rgb(0.6, 0.62, 0.65);
    cr->rectangle(0, kRuler - 1, w, 1);
    cr->fill();
}

void TimelineView::draw_clip(const Cairo::RefPtr<Cairo::Context> &cr, const Track &t, const Clip &c, const Row &r,
                             int audio_index) {
    const Project &p = editor_.project;
    const double x0 = x_of(c.start), x1 = x_of(c.end());
    const double y = r.y + 2, h = r.h - 5;
    const double cw = std::max(2.0, x1 - x0 - 1);
    const Rgb col = clip_color(t, c, audio_index);
    const bool sel = editor_.selected() == c.id;
    const Clip *selc = p.clip(editor_.selected());
    const bool partner = selc && selc->link == c.id;
    const bool offline = !c.path.empty() && !p.media_item(c.path) && !Glib::file_test(c.path, Glib::FILE_TEST_EXISTS);

    cr->save();
    rounded_rect(cr, x0 + 0.5, y, cw, h, 3);
    cr->clip_preserve();
    cr->set_source_rgb(col.r * 0.75, col.g * 0.75, col.b * 0.75);
    cr->fill();

    const double header = t.kind == TrackKind::Overlay ? h : 14;
    // Thumbnails (video and images).
    if (t.kind == TrackKind::Video && c.kind != ClipKind::Text && h > 20) {
        ThumbStrip info;
        auto pb = thumbs_for(c.path, info);
        if (pb && info.count > 0 && info.h > 0) {
            const double th = h - header;
            const double s = th / info.h;
            const double tw = info.w * s;
            const double first = std::max(x0, 0.0);
            const double last = std::min(x1, double(canvas_.get_allocated_width()));
            // Tiles aligned to the clip start.
            const double k0 = std::floor((first - x0) / tw);
            for (double k = k0; x0 + k * tw < last; k += 1) {
                const double tx = x0 + k * tw;
                const Micros src = c.kind == ClipKind::Image ? 0 : c.in + Micros((k * tw + tw / 2) / pps_ * kSecond);
                int idx = info.interval > 0 ? int(src / info.interval) : 0;
                idx = std::clamp(idx, 0, info.count - 1);
                cr->save();
                cr->rectangle(tx, y + header, tw, th);
                cr->clip();
                cr->translate(tx - idx * tw, y + header);
                cr->scale(s, s);
                Gdk::Cairo::set_source_pixbuf(cr, pb, 0, 0);
                cr->paint_with_alpha(0.92);
                cr->restore();
            }
        }
    }
    // Waveform (audio).
    if (t.kind == TrackKind::Audio) {
        auto it = peaks_.find(c.path);
        if (it == peaks_.end())
            it = peaks_.emplace(c.path, editor_.analyzer.peaks(c.path)).first;
        const auto &pk = it->second;
        const double top = y + header, wh = h - header;
        const double mid = top + wh / 2;
        if (pk && !pk->empty()) {
            const double first = std::max(x0, 0.0);
            const double last = std::min(x1, double(canvas_.get_allocated_width()));
            const double vol = std::min(1.5, c.volume) * std::pow(10.0, audio_gain_db(c) / 20.0);
            cr->set_source_rgba(0.88, 0.97, 0.88, 0.85);
            cr->set_line_width(1);
            for (double x = std::floor(first); x < last; x += 1) {
                const Micros a = c.in + Micros((x - x0) / pps_ * kSecond);
                const Micros b = c.in + Micros((x + 1 - x0) / pps_ * kSecond);
                std::size_t ia = std::size_t(std::max<Micros>(0, a) * Analyzer::kPeaksPerSecond / kSecond);
                std::size_t ib = std::size_t(std::max<Micros>(0, b) * Analyzer::kPeaksPerSecond / kSecond) + 1;
                ib = std::min(ib, pk->size());
                int m = 0;
                for (std::size_t i = ia; i < ib; ++i)
                    m = std::max<int>(m, (*pk)[i]);
                const double amp = std::min(1.0, m / 255.0 * vol) * (wh / 2 - 1);
                cr->move_to(x + 0.5, mid - amp);
                cr->line_to(x + 0.5, mid + amp + 0.5);
            }
            cr->stroke();
        }
        // Volume line: centre of the clip is 100 %, top is 200 %.
        const double vy = top + wh * (1 - std::clamp(c.volume, 0.0, 2.0) / 2);
        cr->set_source_rgba(1, 0.85, 0.35, 0.9);
        cr->set_line_width(1.2);
        double fin = 0, fout = 0;
        if (const Effect *f = c.effect("afade")) {
            fin = effect_value(*f, "in") * pps_;
            fout = effect_value(*f, "out") * pps_;
        }
        cr->move_to(x0, fin > 0 ? top + wh : vy);
        cr->line_to(x0 + fin, vy);
        cr->line_to(x1 - fout, vy);
        cr->line_to(x1, fout > 0 ? top + wh : vy);
        cr->stroke();
    }
    // Header strip and name.
    cr->set_source_rgba(col.r, col.g, col.b, t.kind == TrackKind::Overlay ? 1.0 : 0.95);
    cr->rectangle(x0, y, cw + 1, header);
    cr->fill();
    // Crossfade in.
    if (c.transition > 0 && p.previous_adjacent(c.id)) {
        const double tw = c.transition / double(kSecond) * pps_;
        cr->set_source_rgba(1, 1, 1, 0.22);
        cr->move_to(x0, y + h);
        cr->line_to(x0 + tw, y);
        cr->line_to(x0, y);
        cr->close_path();
        cr->fill();
        cr->set_source_rgba(1, 1, 1, 0.7);
        cr->set_line_width(1);
        cr->move_to(x0, y);
        cr->line_to(x0 + tw, y + h);
        cr->move_to(x0, y + h);
        cr->line_to(x0 + tw, y);
        cr->stroke();
    }
    if (offline) {
        cr->set_source_rgba(0.75, 0.15, 0.15, 0.55);
        cr->rectangle(x0, y, cw + 1, h);
        cr->fill();
    }
    std::string name = (c.kind == ClipKind::Text ? "T  " : "") + c.name;
    if (offline)
        name += "  (media offline)";
    if (c.xf.opacity < 0.999 && t.kind != TrackKind::Audio) {
        char op[32];
        std::snprintf(op, sizeof op, "  \u00b7 %d %%", int(std::lround(c.xf.opacity * 100)));
        name += op;
    }
    if (!c.effects.empty() && t.kind != TrackKind::Audio)
        name += "  \u2726";
    auto layout = canvas_.create_pango_layout(name);
    Pango::FontDescription fd(t.kind == TrackKind::Overlay ? "Sans Bold 8.5" : "Sans Bold 8");
    layout->set_font_description(fd);
    layout->set_width(int(std::max(0.0, cw - 22) * PANGO_SCALE));
    layout->set_ellipsize(Pango::ELLIPSIZE_END);
    int tw, th;
    layout->get_pixel_size(tw, th);
    cr->set_source_rgb(c.kind == ClipKind::Text ? 0.15 : 1, c.kind == ClipKind::Text ? 0.10 : 1,
                       c.kind == ClipKind::Text ? 0.05 : 1);
    cr->move_to(std::max(x0, 0.0) + 4, y + (header - th) / 2);
    layout->show_in_cairo_context(cr);
    // Linked badge.
    if (c.link && cw > 30) {
        cr->set_source_rgb(1, 1, 1);
        cr->set_line_width(1.3);
        const double bx = x0 + cw - 12, by = y + 7;
        cr->begin_new_path();
        cr->arc(bx - 2.5, by, 3, 0, 2 * M_PI);
        cr->stroke();
        cr->begin_new_path();
        cr->arc(bx + 2.5, by, 3, 0, 2 * M_PI);
        cr->stroke();
    }
    cr->restore();

    // Out-of-sync badge for a split pair (J and L cuts).
    if (!c.link && c.pair && t.kind == TrackKind::Audio) {
        if (const Clip *v = p.clip(c.pair)) {
            const Micros off = (c.start - c.in) - (v->start - v->in);
            if (std::llabs(off) >= p.frame_time(1)) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%+.1f s", double(off) / kSecond);
                auto bl = canvas_.create_pango_layout(buf);
                Pango::FontDescription bfd("Sans Bold 7.5");
                bl->set_font_description(bfd);
                int bw, bh;
                bl->get_pixel_size(bw, bh);
                const double bx = std::max(x0, 0.0) + 4, by = y + h - bh - 6;
                rounded_rect(cr, bx, by, bw + 8, bh + 2, 3);
                cr->set_source_rgb(0.75, 0.18, 0.15);
                cr->fill();
                cr->set_source_rgb(1, 1, 1);
                cr->move_to(bx + 4, by + 1);
                bl->show_in_cairo_context(cr);
            }
        }
    }

    // Selection.
    if (sel || partner) {
        rounded_rect(cr, x0 + 1, y + 0.5, cw - 1, h - 1, 3);
        cr->set_source_rgb(0.98, 0.66, 0.15);
        cr->set_line_width(sel ? 2.2 : 1.4);
        if (partner) {
            std::vector<double> dash = {4, 3};
            cr->set_dash(dash, 0);
        }
        cr->stroke();
        cr->unset_dash();
        if (sel && cw > 16) {
            // Trim handles.
            cr->set_source_rgb(0.98, 0.66, 0.15);
            cr->rectangle(x0 + 1, y + h / 2 - 8, 3, 16);
            cr->rectangle(x0 + cw - 3, y + h / 2 - 8, 3, 16);
            cr->fill();
        }
    }
    if (hover_clip_ == c.id && hover_edge_ != 0 && tool_ == Tool::Select) {
        cr->set_source_rgba(1, 1, 1, 0.8);
        const double ex = hover_edge_ < 0 ? x0 + 1 : x0 + cw - 2;
        cr->rectangle(ex, y, 2, h);
        cr->fill();
    }
}

// ---------------------------------------------------------------- input

bool TimelineView::on_press(GdkEventButton *e) {
    canvas_.grab_focus();
    pointer_time_ = std::max<Micros>(0, time_at(e->x));
    if (e->type == GDK_2BUTTON_PRESS && e->button == 1) {
        int edge;
        if (int id = clip_at(e->x, int(e->y), &edge))
            signal_clip_activate.emit(id);
        return true;
    }
    if (e->type != GDK_BUTTON_PRESS)
        return true;
    if (e->y < kRuler) {
        if (e->button == 1) {
            drag_ = Drag::Scrub;
            Micros t = pointer_time_;
            if (snapping && !(e->state & GDK_SHIFT_MASK)) {
                bool s;
                Micros st = snap(t, {}, &s);
                if (s)
                    t = st;
            }
            signal_seek.emit(editor_.project.frame_floor(t));
        }
        return true;
    }
    int edge = 0;
    const int id = clip_at(e->x, int(e->y), &edge);
    if (e->button == 3) {
        if (id) {
            editor_.select(id);
            signal_clip_menu.emit(id, e);
        }
        return true;
    }
    if (e->button != 1)
        return true;
    if (!id) {
        editor_.select(0);
        // Clicking empty space moves the playhead there, like the ruler.
        signal_seek.emit(editor_.project.frame_floor(pointer_time_));
        drag_ = Drag::Scrub;
        return true;
    }
    if (tool_ == Tool::Razor) {
        const Micros t = editor_.project.frame_floor(snapping ? snap(pointer_time_, {}, nullptr) : pointer_time_);
        const bool with = linked && !(e->state & GDK_MOD1_MASK);
        editor_.edit("Split clip", [&](Project &p) { return p.split(id, t, with) != 0; });
        return true;
    }
    editor_.select(id);
    if (!editor_.project.editable(id)) {
        signal_hint.emit("That track is locked.");
        return true;
    }
    const Clip *c = editor_.project.clip(id);
    const Track *t = editor_.project.track_of(id);
    drag_clip_ = id;
    drag_x0_ = e->x;
    drag_y0_ = int(e->y);
    drag_base_ = editor_.project;
    drag_started_ = false;
    if (edge < 0)
        drag_ = Drag::TrimIn;
    else if (edge > 0)
        drag_ = Drag::TrimOut;
    else
        drag_ = Drag::Move;
    // Audio volume line.
    if (drag_ == Drag::Move && t->kind == TrackKind::Audio) {
        const Row *r = row_of(t->id);
        const double top = r->y + 2 + 14, wh = r->h - 5 - 14;
        const double vy = top + wh * (1 - std::clamp(c->volume, 0.0, 2.0) / 2);
        if (std::fabs(e->y - vy) <= 4)
            drag_ = Drag::Volume;
    }
    return true;
}

void TimelineView::apply_drag(double x, int y, guint state) {
    const Clip *base = drag_base_.clip(drag_clip_);
    if (!base)
        return;
    const bool with = linked && !(state & GDK_MOD1_MASK);
    const Micros dt = Micros((x - drag_x0_) / pps_ * kSecond);
    Project tmp = drag_base_;
    bool ok = false;
    snap_guide_ = -1;
    snap_label_.clear();
    std::vector<int> exclude = {drag_clip_};
    if (base->link)
        exclude.push_back(base->link);
    char label[96];
    switch (drag_) {
    case Drag::Move: {
        Micros start = std::max<Micros>(0, base->start + dt);
        bool s1 = false, s2 = false;
        const Micros a = snap(start, exclude, &s1);
        const Micros b = snap(start + base->duration(), exclude, &s2);
        if (s1 && (!s2 || std::llabs(a - start) <= std::llabs(b - start - base->duration()))) {
            start = a;
            snap_guide_ = a;
        } else if (s2) {
            start = b - base->duration();
            snap_guide_ = b;
        }
        start = tmp.frame_floor(std::max<Micros>(0, start));
        int target = tmp.track_of(drag_clip_)->id;
        if (const Row *r = row_at(y)) {
            const Track *rt = tmp.track(r->track);
            const Track *ct = tmp.track_of(drag_clip_);
            if (rt && (rt->kind == TrackKind::Audio) == (ct->kind == TrackKind::Audio))
                target = rt->id;
        }
        ok = tmp.move_to(drag_clip_, target, start, with);
        if (!ok && target != tmp.track_of(drag_clip_)->id)
            ok = tmp.move_to(drag_clip_, tmp.track_of(drag_clip_)->id, start, with);
        std::snprintf(label, sizeof label, "Move to %s", format_time(start, tmp.fps()).c_str());
        signal_hint.emit(label);
        break;
    }
    case Drag::TrimIn: {
        Micros start = base->start + dt;
        bool s = false;
        const Micros st = snap(start, exclude, &s);
        if (s) {
            start = st;
            snap_guide_ = st;
        }
        start = tmp.frame_floor(std::max<Micros>(0, start));
        Micros new_in = base->in + (start - base->start);
        if (base->kind == ClipKind::Media)
            new_in = std::max<Micros>(0, new_in);
        new_in = std::min(new_in, base->out - tmp.frame_time(1));
        ok = tmp.trim_in(drag_clip_, new_in, with);
        std::snprintf(label, sizeof label, "Start %s, length %s", format_time(tmp.clip(drag_clip_)->start, tmp.fps()).c_str(),
                      format_time(tmp.clip(drag_clip_)->duration(), tmp.fps()).c_str());
        signal_hint.emit(label);
        break;
    }
    case Drag::TrimOut: {
        Micros end = base->end() + dt;
        bool s = false;
        const Micros st = snap(end, exclude, &s);
        if (s) {
            end = st;
            snap_guide_ = st;
        }
        Micros new_out = base->out + (tmp.frame_floor(end) - base->end());
        if (base->kind == ClipKind::Media && base->source_length > 0)
            new_out = std::min(new_out, base->source_length);
        new_out = std::max(new_out, base->in + tmp.frame_time(1));
        const bool rip = ripple || (state & GDK_SHIFT_MASK);
        ok = tmp.trim_out(drag_clip_, new_out, with, rip);
        std::snprintf(label, sizeof label, "%sLength %s", rip ? "Ripple trim \u00b7 " : "",
                      format_time(tmp.clip(drag_clip_)->duration(), tmp.fps()).c_str());
        signal_hint.emit(label);
        break;
    }
    case Drag::Volume: {
        const Track *t = drag_base_.track_of(drag_clip_);
        const Row *r = row_of(t->id);
        const double wh = r->h - 5 - 14;
        const double v = std::clamp(base->volume - (y - drag_y0_) / wh * 2.0, 0.0, 2.0);
        tmp.clip(drag_clip_)->volume = std::round(v * 100) / 100;
        ok = true;
        std::snprintf(label, sizeof label, "Clip volume %.0f %%", tmp.clip(drag_clip_)->volume * 100);
        signal_hint.emit(label);
        break;
    }
    default:
        break;
    }
    if (snap_guide_ >= 0) {
        snap_label_ = "Snap to " + format_time(snap_guide_, tmp.fps());
        if (snap_guide_ == editor_.playhead())
            snap_label_ = "Snap to playhead";
    }
    if (ok)
        editor_.drag([&](Project &p) {
            p = tmp;
            return true;
        });
    canvas_.queue_draw();
}

bool TimelineView::on_motion(GdkEventMotion *e) {
    pointer_time_ = std::max<Micros>(0, time_at(e->x));
    if (drag_ == Drag::Scrub) {
        Micros t = pointer_time_;
        if (snapping && !(e->state & GDK_SHIFT_MASK)) {
            bool s;
            Micros st = snap(t, {}, &s);
            if (s)
                t = st;
        }
        signal_seek.emit(editor_.project.frame_floor(t));
        return true;
    }
    if (drag_ != Drag::None) {
        if (!drag_started_) {
            if (std::fabs(e->x - drag_x0_) < 3 && std::abs(int(e->y) - drag_y0_) < 3)
                return true;
            drag_started_ = true;
            const char *label = drag_ == Drag::Move      ? "Move clip"
                                : drag_ == Drag::Volume  ? "Clip volume"
                                : drag_ == Drag::TrimIn  ? "Trim clip start"
                                                         : "Trim clip end";
            editor_.begin_drag(label);
        }
        apply_drag(e->x, int(e->y), e->state);
        return true;
    }
    int edge = 0;
    const int id = clip_at(e->x, int(e->y), &edge);
    if (id != hover_clip_ || edge != hover_edge_ || tool_ == Tool::Razor) {
        hover_clip_ = id;
        hover_edge_ = edge;
        if (auto win = canvas_.get_window()) {
            if (tool_ == Tool::Razor)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), "crosshair"));
            else if (edge)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), edge < 0 ? "w-resize" : "e-resize"));
            else
                win->set_cursor();
        }
        canvas_.queue_draw();
    }
    return true;
}

bool TimelineView::on_release(GdkEventButton *) {
    if (drag_ != Drag::None && drag_ != Drag::Scrub && drag_started_)
        editor_.end_drag();
    drag_ = Drag::None;
    drag_started_ = false;
    snap_guide_ = -1;
    canvas_.queue_draw();
    return true;
}

bool TimelineView::on_leave(GdkEventCrossing *) {
    if (hover_clip_) {
        hover_clip_ = 0;
        hover_edge_ = 0;
        canvas_.queue_draw();
    }
    return false;
}

bool TimelineView::on_scroll(GdkEventScroll *e) {
    double dx = 0, dy = 0;
    if (e->direction == GDK_SCROLL_SMOOTH) {
        dx = e->delta_x;
        dy = e->delta_y;
    } else if (e->direction == GDK_SCROLL_UP) {
        dy = -1;
    } else if (e->direction == GDK_SCROLL_DOWN) {
        dy = 1;
    } else if (e->direction == GDK_SCROLL_LEFT) {
        dx = -1;
    } else if (e->direction == GDK_SCROLL_RIGHT) {
        dx = 1;
    }
    if (e->state & GDK_CONTROL_MASK) {
        if (dy != 0)
            set_zoom(pps_ * (dy < 0 ? 1.25 : 0.8), double(time_at(e->x)) / kSecond);
        return true;
    }
    if (e->state & GDK_SHIFT_MASK)
        return false;  // the scrolled window scrolls the tracks
    const double step = 60.0 / pps_;
    hadj_->set_value(std::clamp(hadj_->get_value() + (dx != 0 ? dx : dy) * step, 0.0,
                                std::max(0.0, hadj_->get_upper() - hadj_->get_page_size())));
    return true;
}

bool TimelineView::on_drag_motion_canvas(const Glib::RefPtr<Gdk::DragContext> &, int x, int y, guint) {
    const Row *r = row_at(y);
    drop_track_ = r ? r->track : 0;
    drop_time_ = editor_.project.frame_floor(std::max<Micros>(0, snap(time_at(x), {}, nullptr)));
    canvas_.queue_draw();
    return false;
}

void TimelineView::on_drop(const Glib::RefPtr<Gdk::DragContext> &ctx, int x, int y, const Gtk::SelectionData &data,
                           guint info, guint time) {
    std::vector<std::string> paths;
    if (info == 1) {
        const std::string p = data.get_data_as_string();
        if (!p.empty())
            paths.push_back(p);
    } else {
        for (const auto &uri : data.get_uris()) {
            try {
                paths.push_back(Glib::filename_from_uri(uri));
            } catch (const Glib::Error &) {
            }
        }
    }
    const Row *r = row_at(y);
    const Micros t = editor_.project.frame_floor(std::max<Micros>(0, snap(time_at(x), {}, nullptr)));
    drop_time_ = -1;
    canvas_.queue_draw();
    ctx->drag_finish(!paths.empty(), false, time);
    if (!paths.empty())
        signal_drop.emit(paths, t, r ? r->track : 0);
}
