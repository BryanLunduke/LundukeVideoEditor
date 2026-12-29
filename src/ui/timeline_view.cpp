// SPDX-License-Identifier: GPL-3.0-or-later

#include "timeline_view.hpp"

#include "../engine/effects.hpp"
#include "../engine/stabilize.hpp"
#include "glyphs.hpp"
#include "theme.hpp"
#include "bubble_place.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <set>

using namespace lve;

namespace {

constexpr int kRuler = 28;
constexpr int kHeaderWidth = 176;
constexpr int kEdge = 6;  // pixels that grab a clip edge
constexpr double kSnapPx = 8;
constexpr int kLabel = 17;  // the name strip on top of a clip

int row_height(TrackKind k, bool compact = false) {
    switch (k) {
    case TrackKind::Video:
        return compact ? 50 : 66;
    case TrackKind::Overlay:
        return compact ? 30 : 38;
    case TrackKind::Audio:
        return compact ? 42 : 54;
    }
    return compact ? 42 : 54;
}

using theme::Rgb;
using theme::mix;

Rgb clip_color(const Track &t, const Clip &c, int audio_index) {
    if (c.kind == ClipKind::Text)
        return theme::kTitle;
    if (c.kind == ClipKind::Image)
        return theme::kPicture;
    if (c.kind == ClipKind::Adjust)
        return theme::Rgb{0.56, 0.42, 0.82};
    if (t.kind == TrackKind::Audio)
        return theme::audio_color(audio_index);
    return theme::kVideo;
}

Rgb track_color(TrackKind k, int audio_index) {
    return k == TrackKind::Audio ? theme::audio_color(audio_index) : k == TrackKind::Overlay ? theme::kTitle : theme::kVideo;
}

void rounded_rect(const Cairo::RefPtr<Cairo::Context> &cr, double x, double y, double w, double h, double r) {
    theme::rounded_rect(cr, x, y, w, h, r);
}

double ease_out(double t) { return 1 - std::pow(1 - std::clamp(t, 0.0, 1.0), 3); }

// The same HH:MM:SS[:FF] timecode as the transport (review-1 V1): frames
// only on ticks that fall between whole seconds.
std::string tick_label(double secs, double fps) {
    char buf[40];
    const int ifps = std::max(1, int(std::lround(fps)));
    const long long total = (long long)std::llround(secs * ifps);
    const long long s = total / ifps;
    const int f = int(total % ifps);
    if (f != 0)
        std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld:%02d", s / 3600, (s / 60) % 60, s % 60, f);
    else
        std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld", s / 3600, (s / 60) % 60, s % 60);
    return buf;
}

}  // namespace

TimelineView::TimelineView(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL), editor_(editor) {
    vscroll_.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    get_style_context()->add_class("lve-timeline");
    hadj_ = Gtk::Adjustment::create(0, 0, 60, 1, 10, 10);
    hscroll_.set_orientation(Gtk::ORIENTATION_HORIZONTAL);
    hscroll_.set_adjustment(hadj_);
    hadj_->signal_value_changed().connect([this] {
        redraw();
        signal_view_changed.emit();
    });

    time_label_.set_size_request(kHeaderWidth, kRuler);
    time_label_.set_xalign(0.1);
    time_label_.get_style_context()->add_class("lve-timecode-small");
    headers_.get_style_context()->add_class("lve-track-headers");
    headers_.pack_start(time_label_, Gtk::PACK_SHRINK);
    set_redraw_on_allocate(true);
    headers_.set_redraw_on_allocate(true);
    canvas_.set_redraw_on_allocate(true);
    vscroll_.set_redraw_on_allocate(true);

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
    canvas_.signal_style_updated().connect([this] { invalidate_label_layouts(); });
    canvas_.signal_screen_changed().connect([this](const Glib::RefPtr<Gdk::Screen> &) { invalidate_label_layouts(); });

    std::vector<Gtk::TargetEntry> targets = {Gtk::TargetEntry(kMediaTarget, Gtk::TARGET_SAME_APP, 1),
                                             Gtk::TargetEntry("text/uri-list", Gtk::TargetFlags(0), 2)};
    canvas_.drag_dest_set(targets, Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    canvas_.signal_drag_data_received().connect(sigc::mem_fun(*this, &TimelineView::on_drop));
    canvas_.signal_drag_motion().connect(sigc::mem_fun(*this, &TimelineView::on_drag_motion_canvas), false);
    canvas_.signal_drag_leave().connect([this](const Glib::RefPtr<Gdk::DragContext> &, guint) {
        drop_time_ = -1;
        redraw();
    });

    right_.pack_start(canvas_, Gtk::PACK_EXPAND_WIDGET);
    outer_.pack_start(headers_, Gtk::PACK_SHRINK);
    outer_.pack_start(right_, Gtk::PACK_EXPAND_WIDGET);
    vscroll_.add(outer_);
    canvas_.signal_size_allocate().connect([this](Gtk::Allocation &a) {
        // A pane resize can leave the ruler window unpainted until a later
        // expose. Mark the cached layer dirty and redraw after allocation.
        layer_dirty_ = true;
        auto alive = alive_;
        Glib::signal_idle().connect_once([this, alive] {
            if (alive && *alive)
                repaint();
        });
        if (fit_pending_ && a.get_width() > 1)
            Glib::signal_idle().connect_once([this, alive] {
                if (alive && *alive)
                    zoom_to_fit();
            });
    });
    headers_.signal_size_allocate().connect([this](Gtk::Allocation &) {
        auto alive = alive_;
        Glib::signal_idle().connect_once([this, alive] {
            if (alive && *alive)
                repaint();
        });
    });
    hspacer_.set_size_request(kHeaderWidth, -1);
    hbar_.pack_start(hspacer_, Gtk::PACK_SHRINK);
    hbar_.pack_start(hscroll_, Gtk::PACK_EXPAND_WIDGET);
    minimap_.set_size_request(-1, 22);
    minimap_.set_tooltip_text("Overview of the whole sequence: drag the window to pan, drag an edge to zoom");
    minimap_.add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
    minimap_.signal_draw().connect(sigc::mem_fun(*this, &TimelineView::on_minimap_draw));
    minimap_.signal_button_press_event().connect(sigc::mem_fun(*this, &TimelineView::on_minimap_press));
    minimap_.signal_button_release_event().connect(sigc::mem_fun(*this, &TimelineView::on_minimap_release));
    minimap_.signal_motion_notify_event().connect(sigc::mem_fun(*this, &TimelineView::on_minimap_motion));
    pack_start(minimap_, Gtk::PACK_SHRINK);
    pack_start(vscroll_, Gtk::PACK_EXPAND_WIDGET);
    pack_start(hbar_, Gtk::PACK_SHRINK);

    // Pinch to zoom around the middle of the pinch.
    pinch_ = Gtk::GestureZoom::create(canvas_);
    pinch_->signal_begin().connect([this](GdkEventSequence *) { pinch_base_ = pps_; });
    pinch_->signal_scale_changed().connect([this](double scale) {
        double cx = 0, cy = 0;
        if (!pinch_->get_bounding_box_center(cx, cy))
            cx = canvas_.get_allocated_width() / 2.0;
        set_zoom(pinch_base_ * scale, double(time_at(cx)) / kSecond, false);
    });

    // Rename a marker: click its flag.
    marker_entry_.set_width_chars(18);
    marker_entry_.set_margin_start(6);
    marker_entry_.set_margin_end(6);
    marker_entry_.set_margin_top(6);
    marker_entry_.set_margin_bottom(6);
    marker_pop_.add(marker_entry_);
    marker_pop_.set_relative_to(canvas_);
    marker_entry_.show();
    marker_entry_.signal_activate().connect([this] { marker_pop_.popdown(); });
    marker_pop_.signal_closed().connect([this] {
        const int i = marker_index_;
        marker_index_ = -1;
        const std::string name = marker_entry_.get_text();
        if (i < 0 || name.empty())
            return;
        editor_.edit("Rename marker", [i, name](Project &p) {
            if (i >= int(p.markers.size()) || p.markers[i].name == name)
                return false;
            p.markers[i].name = name;
            return true;
        });
    });

    changed_conn_ = editor_.signal_changed.connect([this] { refresh(); });
    selection_conn_ = editor_.signal_selection.connect([this] {
        if (key_clip_ && !editor_.is_selected(key_clip_))
            clear_key_selection();
        if (editor_.selected() && theme::animations())
            start_tick(sel_tick_, sel_t0_, 140);
        redraw();
    });
    playhead_conn_ = editor_.signal_playhead.connect([this](bool from_preview) {
        const double before = hadj_ ? hadj_->get_value() : 0;
        if (from_preview)
            ensure_visible(editor_.playhead());
        time_label_.set_text(format_time(editor_.playhead(), editor_.project.fps()));
        // Only the playhead moved: the cached clip layer stays valid
        // (review-1 P2). A scroll (playhead walked off the edge) still
        // needs a full paint.
        if (hadj_ && hadj_->get_value() != before) {
            canvas_.queue_draw();
        } else {
            const double nx = x_of(editor_.playhead());
            invalidate_playhead(last_playhead_x_, nx);
            last_playhead_x_ = nx;
        }
        minimap_.queue_draw();
    });
    media_conn_ = editor_.signal_media_update.connect([this](const MediaUpdate &u) {
        for (const auto &path : u.paths) {
            if (u.has(AnalyzeThumbnails) || u.has(AnalyzeProxy) || u.has(AnalyzeReload)) {
                thumbs_.erase(path);
                thumb_ready_.erase(path);
            }
            if (u.has(AnalyzePeaks))
                peaks_.erase(path);
            offline_.erase(path);
            ++media_gen_[path];
            for (auto it = clip_bodies_.begin(); it != clip_bodies_.end();) {
                const Clip *c = editor_.project.clip(it->first);
                if (c && c->path == path)
                    it = clip_bodies_.erase(it);
                else
                    ++it;
            }
        }
        redraw();
    });
    // Files can come back (a drive plugged in) or go while the window is in
    // the background: check again when it gets focus.
    canvas_.signal_realize().connect([this] {
        if (auto *win = dynamic_cast<Gtk::Window *>(canvas_.get_toplevel()))
            focus_conn_ = win->signal_focus_in_event().connect([this](GdkEventFocus *) {
                if (!offline_.empty()) {
                    offline_.clear();
                    redraw();
                }
                return false;
            });
    });
    refresh();
    render_tick_ = Glib::signal_timeout().connect(
        [this] {
            if (stabilize_status().running)
                redraw();
            return true;
        },
        200);
}

// Whether a clip's file is missing, checked once per path (not a stat per
// clip per paint).
bool TimelineView::is_offline(const std::string &path) const {
    auto it = offline_.find(path);
    if (it == offline_.end())
        it = offline_.emplace(path, !Glib::file_test(path, Glib::FILE_TEST_EXISTS)).first;
    return it->second;
}

TimelineView::~TimelineView() {
    if (alive_)
        *alive_ = false;
    focus_conn_.disconnect();
    if (zoom_tick_)
        canvas_.remove_tick_callback(zoom_tick_);
    if (settle_tick_)
        canvas_.remove_tick_callback(settle_tick_);
    if (sel_tick_)
        canvas_.remove_tick_callback(sel_tick_);
    if (glide_tick_)
        canvas_.remove_tick_callback(glide_tick_);
    if (thumb_tick_)
        canvas_.remove_tick_callback(thumb_tick_);
    changed_conn_.disconnect();
    selection_conn_.disconnect();
    playhead_conn_.disconnect();
    media_conn_.disconnect();
    render_tick_.disconnect();
}

// Anything but the playhead changed: rebuild the cached clip layer on the
// next paint.
void TimelineView::invalidate_playhead(double old_x, double new_x) {
    const int h = canvas_.get_allocated_height();
    auto strip = [&](double x) {
        const int x0 = std::max(0, int(std::floor(x)) - 28);
        const int x1 = int(std::ceil(x)) + 88;  // line plus the timecode bubble
        canvas_.queue_draw_area(x0, 0, std::max(1, x1 - x0), h);
    };
    if (old_x >= 0)
        strip(old_x);
    strip(new_x);
}

void TimelineView::redraw() {
    layer_dirty_ = true;
    mini_layer_.clear();
    canvas_.queue_draw();
    minimap_.queue_draw();
    headers_.queue_draw();
    time_label_.queue_draw();
    queue_draw();
}

void TimelineView::repaint() {
    redraw();
    vscroll_.queue_draw();
    headers_.queue_draw();
    for (auto *child : headers_.get_children()) {
        child->queue_draw();
        if (auto *box = dynamic_cast<Gtk::Container *>(child))
            for (auto *inner : box->get_children())
                inner->queue_draw();
    }
    if (canvas_.get_has_window()) {
        if (auto win = canvas_.get_window())
            win->invalidate_rect(Gdk::Rectangle(0, 0, win->get_width(), win->get_height()), false);
    }
    if (get_has_window()) {
        if (auto win = get_window())
            win->invalidate_rect(Gdk::Rectangle(0, 0, win->get_width(), win->get_height()), true);
    }
}

// Redraw every frame for MS milliseconds after now (one short animation).
void TimelineView::start_tick(guint &tick, gint64 &t0, int ms) {
    t0 = g_get_monotonic_time();
    if (tick)
        return;
    guint *tp = &tick;
    gint64 *tp0 = &t0;
    tick = canvas_.add_tick_callback([this, tp, tp0, ms](const Glib::RefPtr<Gdk::FrameClock> &) {
        // Selection and filmstrip fades only dirty the cached clip bodies
        // that actually changed; the rest of the layer stays valid.
        layer_dirty_ = true;
        canvas_.queue_draw();
        if (g_get_monotonic_time() - *tp0 > gint64(ms) * 1000 + 20000) {
            *tp = 0;
            layer_dirty_ = true;
            canvas_.queue_draw();
            return false;
        }
        return true;
    });
}

void TimelineView::set_tool(Tool t) {
    tool_ = t;
    redraw();
    if (auto win = canvas_.get_window()) {
        if (t == Tool::Razor)
            win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), "crosshair"));
        else
            win->set_cursor();
    }
    if (t == Tool::Trim)
        signal_hint.emit("Trim: drag a cut to roll it, a clip to slip it, Shift-drag a clip to slide it; "
                         "+ or \u2212 and a number of frames for an exact trim");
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

void TimelineView::apply_zoom(double pps, double anchor) {
    pps = std::clamp(pps, 1.0, 600.0);
    const double w = canvas_.get_allocated_width();
    const double anchor_x = (anchor - hadj_->get_value()) * pps_;
    pps_ = pps;
    update_scroll();
    double value = anchor - (anchor_x >= 0 && anchor_x <= w ? anchor_x : w / 2) / pps_;
    hadj_->set_value(std::max(0.0, value));
    if (zoom_preview_ && layer_) {
        canvas_.queue_draw();
    } else {
        clip_bodies_.clear();
        redraw();
    }
    signal_zoom_changed.emit(pps_);
    signal_view_changed.emit();
}

void TimelineView::set_zoom(double pps, double anchor, bool animate) {
    pps = std::clamp(pps, 1.0, 600.0);
    if (anchor < 0)
        anchor = double(editor_.playhead()) / kSecond;
    if (!animate || !theme::animations() || !canvas_.get_mapped()) {
        if (zoom_tick_) {
            canvas_.remove_tick_callback(zoom_tick_);
            zoom_tick_ = 0;
        }
        apply_zoom(pps, anchor);
        return;
    }
    // Smooth zoom about the anchor (the pointer for Ctrl+wheel): ~150 ms,
    // geometric so it feels even at every scale.
    zoom_from_ = pps_;
    zoom_to_ = pps;
    zoom_anchor_ = anchor;
    zoom_t0_ = g_get_monotonic_time();
    zoom_preview_ = true;
    if (!zoom_tick_)
        zoom_tick_ = canvas_.add_tick_callback([this](const Glib::RefPtr<Gdk::FrameClock> &) {
            const double t = (g_get_monotonic_time() - zoom_t0_) / 150000.0;
            const double e = ease_out(t);
            apply_zoom(zoom_from_ * std::pow(zoom_to_ / zoom_from_, e), zoom_anchor_);
            if (t >= 1) {
                zoom_tick_ = 0;
                zoom_preview_ = false;
                clip_bodies_.clear();
                apply_zoom(zoom_to_, zoom_anchor_);
                return false;
            }
            return true;
        });
}

void TimelineView::zoom_to_fit() {
    if (canvas_.get_allocated_width() <= 1 || !canvas_.get_mapped()) {
        // Not laid out yet: fit once it has a width.
        fit_pending_ = true;
        return;
    }
    fit_pending_ = false;
    const double d = std::max(1.0, double(editor_.project.duration()) / kSecond);
    const double w = std::max(200, canvas_.get_allocated_width() - 24);
    const double target = std::clamp(w / d, 1.0, 600.0);
    // Animated: the view eases to the whole project from the left edge.
    hadj_->set_value(0);
    set_zoom(target, 0, true);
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

std::uint64_t TimelineView::clip_body_sig(const Clip &c, const Track &t, double cw, double h, int alpha_q,
                                         int audio_index) const {
    auto mix = [](std::uint64_t hsh, std::uint64_t v) {
        hsh ^= v + 0x9e3779b97f4a7c15ull + (hsh << 6) + (hsh >> 2);
        return hsh;
    };
    auto mixs = [&](std::uint64_t hsh, const std::string &s) {
        for (unsigned char ch : s)
            hsh = mix(hsh, ch);
        return mix(hsh, s.size());
    };
    std::uint64_t hsh = 1469598103934665603ull;
    hsh = mix(hsh, std::uint64_t(c.id));
    hsh = mix(hsh, std::uint64_t(c.kind));
    hsh = mixs(hsh, c.path);
    hsh = mixs(hsh, c.name);
    hsh = mix(hsh, std::uint64_t(c.in));
    hsh = mix(hsh, std::uint64_t(c.out));
    hsh = mix(hsh, std::uint64_t(c.start));
    hsh = mix(hsh, std::uint64_t(c.hold));
    hsh = mix(hsh, std::uint64_t(std::llround(c.speed * 1000)));
    hsh = mix(hsh, std::uint64_t(c.link));
    hsh = mix(hsh, std::uint64_t(c.pair));
    hsh = mix(hsh, c.fit ? 1 : 0);
    hsh = mix(hsh, c.fill ? 1 : 0);
    hsh = mix(hsh, std::uint64_t(std::llround(c.xf.opacity * 1000)));
    hsh = mix(hsh, std::uint64_t(std::llround(c.xf.scale * 1000)));
    hsh = mix(hsh, std::uint64_t(std::llround(c.volume * 1000)));
    hsh = mixs(hsh, c.text.text);
    hsh = mix(hsh, std::uint64_t(c.transition));
    hsh = mix(hsh, std::uint64_t(c.transition_type));
    hsh = mix(hsh, std::uint64_t(t.kind));
    hsh = mix(hsh, std::uint64_t(audio_index));
    hsh = mix(hsh, std::uint64_t(std::llround(cw * 10)));
    hsh = mix(hsh, std::uint64_t(std::llround(h * 10)));
    hsh = mix(hsh, std::uint64_t(std::llround(pps_ * 100)));
    hsh = mix(hsh, std::uint64_t(alpha_q));
    hsh = mix(hsh, (!c.path.empty() && is_offline(c.path)) ? 1 : 0);
    auto git = media_gen_.find(c.path);
    hsh = mix(hsh, git == media_gen_.end() ? 0 : git->second);
    hsh = mix(hsh, thumbs_.contains(c.path) ? 1 : 0);
    hsh = mix(hsh, peaks_.count(c.path) ? 1 : 0);
    for (const auto &e : c.effects) {
        hsh = mixs(hsh, e.type);
        hsh = mix(hsh, e.enabled ? 1 : 0);
        for (const auto &kv : e.params) {
            hsh = mixs(hsh, kv.first);
            hsh = mix(hsh, std::uint64_t(std::llround(kv.second * 1000)));
        }
    }
    for (const auto &kv : c.keys) {
        hsh = mixs(hsh, kv.first);
        for (const auto &k : kv.second) {
            hsh = mix(hsh, std::uint64_t(k.t));
            hsh = mix(hsh, std::uint64_t(std::llround(k.v * 1000)));
        }
    }
    if (key_clip_ == c.id)
        hsh = mix(hsh, std::uint64_t(key_time_));
    if (hover_key_clip_ == c.id)
        hsh = mix(hsh, 1);
    // The transition wedge depends on the clip before this one, including
    // whether it is still adjacent and how much lead the overlap needs.
    if (const Clip *prev = editor_.project.previous_adjacent(c.id)) {
        hsh = mix(hsh, std::uint64_t(prev->id));
        hsh = mix(hsh, std::uint64_t(prev->start));
        hsh = mix(hsh, std::uint64_t(prev->in));
        hsh = mix(hsh, std::uint64_t(prev->out));
        hsh = mix(hsh, std::uint64_t(prev->hold));
        hsh = mix(hsh, std::uint64_t(std::llround(prev->speed * 1000)));
        hsh = mix(hsh, std::uint64_t(prev->source_length));
        hsh = mix(hsh, std::uint64_t(editor_.project.transition_lead(c)));
    } else {
        hsh = mix(hsh, 0);
    }
    // Body cache is in clip-local coordinates; blit at x0. Horizontal drags
    // reuse the same surface instead of rebuilding for every pixel.
    return hsh;
}

void TimelineView::visible_range(Micros &a, Micros &b) const {
    const double w = std::max(1, canvas_.get_allocated_width());
    a = time_at(0);
    b = time_at(w);
}

std::set<std::string> TimelineView::visible_media() const {
    Micros a = 0, b = 0;
    visible_range(a, b);
    std::set<std::string> out;
    for (const auto &t : editor_.project.tracks)
        for (const auto &c : t.clips)
            if (!c.path.empty() && c.end() > a && c.start < b)
                out.insert(c.path);
    return out;
}

bool TimelineView::clip_body_cached(int clip_id) const {
    auto it = clip_bodies_.find(clip_id);
    return it != clip_bodies_.end() && it->second.ready && it->second.surface;
}

void TimelineView::prefetch_clip_bodies() {
    // Force a paint so tests can inspect the body cache.
    canvas_.queue_draw();
    auto win = canvas_.get_window();
    if (win)
        canvas_.get_window()->process_updates(false);
}

void TimelineView::refresh() {
    if (drag_ != Drag::None && drag_base_.sequence_id != editor_.project.sequence_id)
        abort_drag();
    else if (drag_ != Drag::None && drag_clip_ && !editor_.project.clip(drag_clip_) && drag_ != Drag::Box &&
             drag_ != Drag::Scrub && drag_ != Drag::MoveMany)
        abort_drag();
    layout();
    rebuild_headers();
    sync_headers();
    update_scroll();
    for (auto it = clip_bodies_.begin(); it != clip_bodies_.end();) {
        if (!editor_.project.clip(it->first))
            it = clip_bodies_.erase(it);
        else
            ++it;
    }
    redraw();
}

std::string TimelineView::short_name(const Track &t) const {
    int n = 0;
    for (const auto &x : editor_.project.tracks) {
        if (x.kind == t.kind)
            ++n;
        if (x.id == t.id)
            break;
    }
    if (t.captions)
        return "CC";
    const char *prefix = t.kind == TrackKind::Audio ? "A" : t.kind == TrackKind::Overlay ? "T" : "V";
    return prefix + std::to_string(n);
}

int TimelineView::height_to_first_audio() const {
    const Project &p = editor_.project;
    int y = kRuler;
    for (const auto &t : p.tracks)
        if (t.picture())
            y += row_height(t.kind, compact_);
    for (const auto &t : p.tracks)
        if (!t.picture()) {
            y += row_height(t.kind, compact_);
            break;
        }
    int mn = 0, nat = 0;
    hbar_.get_preferred_height(mn, nat);  // the scrollbar row
    const int mini = compact_ ? 0 : 22;
    return y + nat + mini + 8;
}

void TimelineView::layout() {
    rows_.clear();
    const Project &p = editor_.project;
    int y = kRuler;
    // Picture tracks top-down (the top layer first), then audio.
    for (auto it = p.tracks.rbegin(); it != p.tracks.rend(); ++it) {
        if (!it->picture())
            continue;
        rows_.push_back({it->id, y, row_height(it->kind, compact_), short_name(*it)});
        y += row_height(it->kind, compact_);
    }
    for (const auto &t : p.tracks) {
        if (t.picture())
            continue;
        rows_.push_back({t.id, y, row_height(t.kind, compact_), short_name(t)});
        y += row_height(t.kind, compact_);
    }
    // The canvas and headers must request the full stack height so the
    // vertical scroller can reach tracks that do not fit in a short pane.
    const int stack = std::max(80, y);
    canvas_.set_size_request(200, stack);
    headers_.set_size_request(kHeaderWidth, stack);
}

int TimelineView::height_for_tracks() const {
    const Project &p = editor_.project;
    int y = kRuler;
    for (const auto &t : p.tracks)
        y += row_height(t.kind, compact_);
    int mn = 0, nat = 0;
    hbar_.get_preferred_height(mn, nat);
    const int mini = compact_ ? 0 : 22;
    return y + nat + mini + 8;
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
        // A rounded header card: colour spine, bold name, flat icon toggles,
        // a slim volume for sound tracks. Title tracks are one slim line.
        auto row = std::make_unique<Gtk::Box>(Gtk::ORIENTATION_HORIZONTAL, 0);
        row->set_size_request(kHeaderWidth, r.h);
        row->set_redraw_on_allocate(true);
        row->get_style_context()->add_class("lve-track-header");
        row->get_style_context()->add_class(t->kind == TrackKind::Audio     ? "audio"
                                            : t->kind == TrackKind::Overlay ? "overlay"
                                                                            : "video");
        HeaderWidgets hw;
        hw.track = t->id;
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
        auto *spine = Gtk::manage(new Gtk::DrawingArea());
        spine->set_size_request(4, -1);
        spine->set_margin_top(3);
        spine->set_margin_bottom(3);
        spine->set_margin_start(6);
        spine->signal_draw().connect([kind, index, spine](const Cairo::RefPtr<Cairo::Context> &cr) {
            const Rgb c = track_color(kind, index);
            theme::rounded_rect(cr, 0, 0, spine->get_allocated_width(), spine->get_allocated_height(), 2);
            cr->set_source_rgb(c.r, c.g, c.b);
            cr->fill();
            return true;
        });
        row->pack_start(*spine, Gtk::PACK_SHRINK);
        const bool slim = t->kind == TrackKind::Overlay;
        auto *inner = Gtk::manage(new Gtk::Box(slim ? Gtk::ORIENTATION_HORIZONTAL : Gtk::ORIENTATION_VERTICAL, 2));
        inner->set_margin_start(8);
        inner->set_margin_end(8);
        inner->set_valign(Gtk::ALIGN_CENTER);
        hw.title = Gtk::manage(new Gtk::Label());
        hw.title->set_xalign(0);
        hw.title->set_ellipsize(Pango::ELLIPSIZE_END);
        hw.title->set_max_width_chars(12);
        hw.title->get_style_context()->add_class("track-name");
        inner->pack_start(*hw.title, slim ? Gtk::PACK_EXPAND_WIDGET : Gtk::PACK_SHRINK);
        auto *buttons = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 3));
        inner->pack_start(*buttons, Gtk::PACK_SHRINK);
        row->pack_start(*inner, Gtk::PACK_EXPAND_WIDGET);
        const int tid = t->id;
        auto toggle = [&](const char *g, const char *tip) {
            auto *b = glyph::toggle(g, tip, "", "lve-track-button");
            b->set_valign(Gtk::ALIGN_CENTER);
            buttons->pack_start(*b, Gtk::PACK_SHRINK);
            return b;
        };
        if (t->kind == TrackKind::Audio) {
            hw.mute = toggle("speaker", "Mute this track");
            hw.solo = toggle("solo", "Solo: hear only the soloed tracks");
            hw.mute->signal_toggled().connect([this, tid, b = hw.mute] {
                glyph::set_button_glyph(*b, b->get_active() ? "mute" : "speaker");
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
        } else {
            hw.eye = toggle("eye", "Show or hide this track");
            hw.eye->signal_toggled().connect([this, tid, b = hw.eye] {
                glyph::set_button_glyph(*b, b->get_active() ? "eye" : "eyeoff");
                if (syncing_)
                    return;
                editor_.edit(b->get_active() ? "Show track" : "Hide track", [&](Project &p) {
                    p.track(tid)->hidden = !b->get_active();
                    return true;
                });
            });
        }
        hw.lock = toggle("unlock", "Lock: no edits on this track");
        hw.lock->signal_toggled().connect([this, tid, b = hw.lock] {
            glyph::set_button_glyph(*b, b->get_active() ? "lock" : "unlock");
            if (syncing_)
                return;
            editor_.edit(b->get_active() ? "Lock track" : "Unlock track", [&](Project &p) {
                p.track(tid)->locked = b->get_active();
                return true;
            });
        });
        if (t->kind == TrackKind::Audio) {
            hw.volume = Gtk::manage(new Gtk::Scale(Gtk::ORIENTATION_HORIZONTAL));
            hw.volume->set_range(0, 2);
            hw.volume->set_increments(0.05, 0.1);
            hw.volume->set_draw_value(false);
            hw.volume->set_size_request(54, -1);
            hw.volume->set_valign(Gtk::ALIGN_CENTER);
            hw.volume->set_tooltip_text("Track volume");
            hw.volume->get_style_context()->add_class("slim");
            buttons->pack_start(*hw.volume, Gtk::PACK_EXPAND_WIDGET);
            hw.volume->signal_button_press_event().connect(
                [this](GdkEventButton *) {
                    editor_.begin_drag("Track volume");
                    return false;
                },
                false);
            hw.volume->signal_button_release_event().connect(
                [this, tid, s = hw.volume](GdkEventButton *) {
                    const bool cancelled = editor_.drag_cancelled();
                    editor_.end_drag();
                    if (cancelled)
                        if (const Track *t = editor_.project.track(tid))
                            s->set_value(t->volume);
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
                s->set_tooltip_text(tip);
                signal_hint.emit(tip);
            });
        }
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
        hw.title->set_text(t->name);
        hw.title->set_tooltip_text(t->name + " (" + (row_of(t->id) ? row_of(t->id)->short_name : std::string()) + ")");
        if (hw.eye) {
            hw.eye->set_active(!t->hidden);
            glyph::set_button_glyph(*hw.eye, t->hidden ? "eyeoff" : "eye");
        }
        if (hw.lock) {
            hw.lock->set_active(t->locked);
            glyph::set_button_glyph(*hw.lock, t->locked ? "lock" : "unlock");
        }
        if (hw.mute) {
            hw.mute->set_active(t->muted);
            glyph::set_button_glyph(*hw.mute, t->muted ? "mute" : "speaker");
        }
        if (hw.solo)
            hw.solo->set_active(t->solo);
        if (hw.volume && !editor_.dragging() && !editor_.drag_cancelled())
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

static const char *fade_type(const Track &t) { return t.kind == TrackKind::Audio ? "afade" : "fade"; }

void TimelineView::fade_handles(const Clip &c, const Row &r, double *in_x, double *out_x, double *cy) const {
    const double x0 = x_of(c.start), x1 = x_of(c.end());
    double fin = 0, fout = 0;
    if (const Effect *f = c.effect(fade_type(*editor_.project.track(r.track)))) {
        if (f->enabled) {
            fin = effect_value(*f, "in") * pps_;
            fout = effect_value(*f, "out") * pps_;
        }
    }
    // Inside the trim grab zone's reach so both stay usable.
    *in_x = x0 + std::max(fin, double(kEdge) + 5);
    *out_x = x1 - 1.5 - std::max(fout, double(kEdge) + 5);
    *cy = r.y + 2 + 6;
}

int TimelineView::fade_handle_at(double x, int y, int *side) const {
    const Row *r = row_at(y);
    if (!r)
        return 0;
    const Track *t = editor_.project.track(r->track);
    if (!t || t->locked)
        return 0;
    for (const auto &c : t->clips) {
        const double x0 = x_of(c.start), x1 = x_of(c.end());
        if (x1 - x0 < 44 || x < x0 || x > x1)
            continue;
        double ix, ox, cy;
        fade_handles(c, *r, &ix, &ox, &cy);
        if (std::fabs(y - cy) > 6)
            continue;
        if (std::fabs(x - ix) <= 6) {
            *side = -1;
            return c.id;
        }
        if (std::fabs(x - ox) <= 6) {
            *side = 1;
            return c.id;
        }
    }
    return 0;
}

void TimelineView::volume_band(const Row &r, double *top, double *height) const {
    const double h = r.h - 7;
    const double hh = h < 34 ? 0 : kLabel;
    *top = r.y + 2 + hh;
    *height = h - hh;
}

int TimelineView::volume_point_at(double x, int y, int *index) const {
    const Row *r = row_at(y);
    if (!r)
        return 0;
    const Track *t = editor_.project.track(r->track);
    if (!t || t->kind != TrackKind::Audio || t->locked)
        return 0;
    double top, wh;
    volume_band(*r, &top, &wh);
    for (const auto &c : t->clips) {
        if (!c.has_keys("volume"))
            continue;
        const auto &k = c.keys.at("volume");
        for (std::size_t i = 0; i < k.size(); ++i) {
            const Micros kt = c.key_to_timeline(k[i].t);
            if (kt < c.start || kt > c.end())
                continue;
            const double px = x_of(kt), py = top + wh * (1 - std::clamp(k[i].v, 0.0, 2.0) / 2);
            if (std::fabs(x - px) <= 5 && std::fabs(y - py) <= 5) {
                *index = int(i);
                return c.id;
            }
        }
    }
    return 0;
}

int TimelineView::key_diamond_at(double x, int y, Micros *kt) const {
    const Row *r = row_at(y);
    if (!r)
        return 0;
    const Track *t = editor_.project.track(r->track);
    if (!t || t->kind == TrackKind::Audio || t->locked)
        return 0;
    const double cy = r->y + 2 + (r->h - 7) - 6;
    if (std::fabs(y - cy) > 8)
        return 0;
    int best = 0;
    Micros best_t = 0;
    double best_d = 8;
    for (const auto &c : t->clips) {
        if (c.keys.empty())
            continue;
        for (Micros k : c.key_timeline_times()) {
            const double x0 = x_of(c.start), x1 = x_of(c.end());
            const double kx = std::clamp(x_of(k), x0 + 6, std::max(x0 + 6, x1 - 6));
            const double d = std::fabs(x - kx);
            if (d < best_d) {
                best_d = d;
                best = c.id;
                best_t = k;
            }
        }
    }
    if (best && kt)
        *kt = best_t;
    return best;
}

int TimelineView::volume_line_at(double x, int y) const {
    const Row *r = row_at(y);
    if (!r)
        return 0;
    const Track *t = editor_.project.track(r->track);
    if (!t || t->kind != TrackKind::Audio || t->locked)
        return 0;
    double top, wh;
    volume_band(*r, &top, &wh);
    for (const auto &c : t->clips) {
        const double x0 = x_of(c.start), x1 = x_of(c.end());
        if (x < x0 + kEdge || x > x1 - kEdge)
            continue;
        const double v = c.key_value("volume", time_at(x), c.volume);
        if (std::fabs(y - (top + wh * (1 - std::clamp(v, 0.0, 2.0) / 2))) <= 4)
            return c.id;
    }
    return 0;
}

void TimelineView::capture_snap_points(const std::vector<int> &exclude) {
    snap_cache_ = drag_base_.tracks.empty() ? editor_.project.snap_points(exclude) : drag_base_.snap_points(exclude);
    snap_cache_.push_back(editor_.playhead());
    snap_exclude_ = exclude;
    snap_rev_ = editor_.project.revision();
    snap_from_drag_ = true;
    ++snap_rebuilds_;
}

lve::Micros TimelineView::snap_for_test(Micros t) { return snap(t, {}, nullptr); }

Micros TimelineView::snap(Micros t, const std::vector<int> &exclude, bool *snapped) {
    if (snapped)
        *snapped = false;
    if (!snapping)
        return t;
    if (drag_ != Drag::None && !snap_from_drag_)
        capture_snap_points(exclude);
    std::vector<Micros> pts;
    if (snap_from_drag_ && drag_ != Drag::None && exclude == snap_exclude_) {
        pts = snap_cache_;
    } else if (snap_rev_ == editor_.project.revision() && exclude == snap_exclude_ && !snap_cache_.empty()) {
        pts = snap_cache_;
    } else {
        pts = editor_.project.snap_points(exclude);
        pts.push_back(editor_.playhead());
        snap_cache_ = pts;
        snap_exclude_ = exclude;
        snap_rev_ = editor_.project.revision();
        snap_from_drag_ = false;
        ++snap_rebuilds_;
    }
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

// The filmstrip as a cairo surface, converted from the PNG once per strip.
// Converting the whole strip with set_source_pixbuf for every tile on every
// draw was most of the timeline's cost (review-1 P2).
Cairo::RefPtr<Cairo::Surface> TimelineView::thumbs_for(const std::string &path, ThumbStrip &info) {
    if (auto *hit = thumbs_.get(path)) {
        info = hit->second;
        return hit->first;
    }
    Cairo::RefPtr<Cairo::Surface> pb;
    ThumbStrip strip;
    if (editor_.analyzer.thumbs(path, strip)) {
        try {
            auto pix = Gdk::Pixbuf::create_from_file(strip.png);
            if (pix) {
                cairo_surface_t *cs = gdk_cairo_surface_create_from_pixbuf(pix->gobj(), 1, nullptr);
                if (cs && cairo_surface_status(cs) == CAIRO_STATUS_SUCCESS)
                    pb = Cairo::RefPtr<Cairo::Surface>(new Cairo::Surface(cs, true));
                else if (cs)
                    cairo_surface_destroy(cs);
            }
        } catch (const Glib::Error &) {
            pb.clear();
        }
    }
    // Bounded LRU: a strip is at most ~8 MB (121 frames of 128x128 ARGB).
    // Past 64 MB the least recently used strips go, not the whole cache.
    const std::size_t bytes = std::size_t(std::max(0, strip.count)) * std::size_t(std::max(0, strip.w)) *
                              std::size_t(std::max(0, strip.h)) * 4;
    thumbs_.put(path, {pb, strip}, std::max<std::size_t>(1, bytes));
    info = strip;
    if (pb && !thumb_ready_.count(path)) {
        thumb_ready_[path] = theme::animations() ? g_get_monotonic_time() : 0;
        if (theme::animations())
            start_tick(thumb_tick_, thumb_t0_, 180);
    }
    return pb;
}

// Filmstrips fade in over about 180 ms the first time they are ready.
double TimelineView::thumb_alpha(const std::string &path) const {
    auto it = thumb_ready_.find(path);
    if (it == thumb_ready_.end() || it->second == 0)
        return 1.0;
    return std::clamp((g_get_monotonic_time() - it->second) / 180000.0, 0.0, 1.0);
}

// ---------------------------------------------------------------- drawing

bool TimelineView::on_draw_canvas(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int w = canvas_.get_allocated_width();
    const int h = canvas_.get_allocated_height();
    // Everything under the playhead is cached in one surface and rebuilt
    // only when something other than the playhead changed (review-1 P2).
    // During playback the preview repaints the whole window every frame;
    // this keeps the timeline's part of that to one blit.
    const LayerKey key{editor_.project.revision(), pps_, hadj_->get_value(), w, h, canvas_.get_scale_factor()};
    if (zoom_preview_ && layer_ && layer_key_.w == w && layer_key_.h == h && layer_key_.scale == key.scale &&
        layer_key_.pps > 0) {
        const double sx = pps_ / layer_key_.pps;
        const double dx = (layer_key_.scroll - hadj_->get_value()) * pps_;
        cr->save();
        cr->translate(dx, 0);
        cr->scale(sx, 1.0);
        cr->set_source(layer_, 0, 0);
        cr->paint();
        cr->restore();
        draw_overlay(cr, w, h);
        return true;
    }
    if (w > 0 && h > 0 && (!layer_ || layer_dirty_ || !(key == layer_key_))) {
        if (!layer_ || layer_key_.w != w || layer_key_.h != h || layer_key_.scale != key.scale) {
            layer_.clear();
            if (auto win = canvas_.get_window())
                layer_ = win->create_similar_image_surface(Cairo::FORMAT_ARGB32, w, h, 0);
        }
        if (layer_) {
            layer_dirty_ = false;  // before drawing: a draw may ask again
            layer_key_ = key;
            auto lc = Cairo::Context::create(layer_);
            draw_layer(lc, w, h);
        }
    }
    if (layer_) {
        cr->set_source(layer_, 0, 0);
        cr->paint();
    } else {
        draw_layer(cr, w, h);
    }
    draw_overlay(cr, w, h);
    return true;
}

void TimelineView::draw_layer(const Cairo::RefPtr<Cairo::Context> &cr, int w, int h) {
    const Project &p = editor_.project;
    const Rgb bg = theme::kTimelineBg;
    cr->set_source_rgb(bg.r, bg.g, bg.b);
    cr->paint();

    // Lanes.
    int audio_index = 0;
    std::map<int, int> audio_of;
    for (const auto &t : p.tracks)
        if (t.kind == TrackKind::Audio)
            audio_of[t.id] = audio_index++;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const Row &r = rows_[i];
        const Track *t = p.track(r.track);
        const Rgb lane = mix(bg, {1, 1, 1}, i % 2 ? 0.025 : 0.045);
        cr->set_source_rgb(lane.r, lane.g, lane.b);
        cr->rectangle(0, r.y, w, r.h - 2);
        cr->fill();
        if (t && t->locked) {
            cr->save();
            cr->rectangle(0, r.y, w, r.h);
            cr->clip();
            cr->set_source_rgba(1, 1, 1, 0.04);
            cr->set_line_width(6);
            for (int x = -r.h; x < w; x += 18) {
                cr->move_to(x, r.y + r.h);
                cr->line_to(x + r.h, r.y);
            }
            cr->stroke();
            cr->restore();
        }
    }

    const bool empty = p.duration() == 0;
    if (empty)
        draw_empty(cr, w, h);

    // Markers: dashed amber lines (the flags are in the ruler).
    for (const auto &m : p.markers) {
        const double x = std::floor(x_of(m.time)) + 0.5;
        if (x < -10 || x > w + 10)
            continue;
        cr->set_source_rgba(theme::kMarker.r, theme::kMarker.g, theme::kMarker.b, 0.35);
        cr->set_line_width(1);
        std::vector<double> dash = {3, 3};
        cr->set_dash(dash, 0);
        cr->move_to(x, kRuler);
        cr->line_to(x, h);
        cr->stroke();
        cr->unset_dash();
    }

    // Ghost of where a dragged clip started.
    if (drag_ == Drag::Move && drag_started_ && drag_orig_start_ >= 0) {
        if (const Clip *c = p.clip(drag_clip_))
            if (const Row *r = row_of(drag_orig_track_)) {
                const double gx = x_of(drag_orig_start_), gw = std::max(2.0, c->duration() / double(kSecond) * pps_ - 1.5);
                rounded_rect(cr, gx + 0.5, r->y + 2.5, gw, r->h - 7, 5);
                cr->set_source_rgba(1, 1, 1, 0.05);
                cr->fill_preserve();
                std::vector<double> dash = {4, 3};
                cr->set_dash(dash, 0);
                cr->set_source_rgba(1, 1, 1, 0.35);
                cr->set_line_width(1);
                cr->stroke();
                cr->unset_dash();
            }
    }

    // Clips.
    for (const auto &r : rows_) {
        const Track *t = p.track(r.track);
        if (!t)
            continue;
        cr->save();
        cr->rectangle(0, r.y - 4, w, r.h + 6);
        cr->clip();
        for (const auto &c : t->clips) {
            if (x_of(c.end()) < -8 || x_of(c.start) > w + 8)
                continue;
            draw_clip(cr, *t, c, r, audio_of.count(t->id) ? audio_of[t->id] : 0);
        }
        if (t->hidden || (t->kind == TrackKind::Audio && !p.audible(*t))) {
            cr->set_source_rgba(bg.r, bg.g, bg.b, 0.6);
            cr->rectangle(0, r.y, w, r.h);
            cr->fill();
        }
        cr->restore();
    }

    // Drop preview.
    if (drop_time_ >= 0) {
        const Row *r = row_of(drop_track_);
        const double x = std::floor(x_of(drop_time_)) + 0.5;
        const auto a = theme::kAccentHi;
        cr->set_source_rgba(a.r, a.g, a.b, 0.9);
        cr->set_line_width(2);
        cr->move_to(x, r ? r->y : kRuler);
        cr->line_to(x, r ? r->y + r->h : h);
        cr->stroke();
        theme::pill(cr, canvas_, x + 6, (r ? r->y : kRuler) + 4, "Drop at " + format_time(drop_time_, p.fps()), a, 8);
    }

    draw_ruler(cr, w);
    draw_render_bar(cr, w);

    // Snap guide: neon line with a soft glow and a pill.
    if (snap_guide_ >= 0) {
        const double x = std::floor(x_of(snap_guide_)) + 0.5;
        const auto a = theme::kAccentHi;
        for (auto [lw, al] : {std::pair<double, double>{10, 0.06}, {6, 0.10}}) {
            cr->set_source_rgba(a.r, a.g, a.b, al);
            cr->set_line_width(lw);
            cr->move_to(x, kRuler);
            cr->line_to(x, h);
            cr->stroke();
        }
        cr->set_source_rgb(a.r, a.g, a.b);
        cr->set_line_width(1.5);
        cr->move_to(x, kRuler);
        cr->line_to(x, h);
        cr->stroke();
        if (!snap_label_.empty())
            theme::pill(cr, canvas_, x + 8, kRuler + 4, snap_label_, a, 8.5);
    }
    // Start / length bubble beside a dragged clip.
    if (!drag_bubble_.empty() && drag_started_) {
        if (const Clip *c = p.clip(drag_clip_))
            if (const Track *t = p.track_of(drag_clip_))
                if (const Row *r = row_of(t->id)) {
                    const double bx = drag_ == Drag::TrimIn ? x_of(c->start) - 150 : x_of(c->end()) + 8;
                    theme::pill(cr, canvas_, std::max(4.0, bx), r->y + r->h / 2.0 - 10, drag_bubble_,
                                {0.9, 0.92, 0.95}, 8, false);
                }
    }
    // Ripple: later clips will shift. Shown while a ripple trim is live.
    if (ripple && drag_started_ && drag_ == Drag::TrimOut) {
        theme::pill(cr, canvas_, 8, kRuler + 4, "Ripple: later clips shift", theme::kAccentHi, 8);
    }

}

// The playhead, the drag box and the razor hint, drawn over the cached layer.
void TimelineView::draw_overlay(const Cairo::RefPtr<Cairo::Context> &cr, int, int h) {
    const Project &p = editor_.project;
    // Playhead: coral line with a glow, timecode bubble in the ruler.
    double ph_x = x_of(editor_.playhead());
    if (glide_tick_ && glide_from_ >= 0) {
        // Glide from where the playhead was to the clicked spot.
        const double t = ease_out((g_get_monotonic_time() - glide_t0_) / 150000.0);
        const double from = x_of(Micros(glide_from_ * kSecond));
        ph_x = from + (ph_x - from) * t;
    }
    const double px = std::floor(ph_x) + 0.5;
    const Rgb ph = theme::kPlayhead;
    cr->set_source_rgba(ph.r, ph.g, ph.b, 0.22);
    cr->set_line_width(5);
    cr->move_to(px, kRuler);
    cr->line_to(px, h);
    cr->stroke();
    cr->set_source_rgb(ph.r, ph.g, ph.b);
    cr->set_line_width(1.5);
    cr->move_to(px, 4);
    cr->line_to(px, h);
    cr->stroke();
    {
        const std::string tc = format_time(editor_.playhead(), p.fps());
        if (!playhead_layout_ || playhead_tc_ != tc) {
            playhead_layout_ = canvas_.create_pango_layout(tc);
            Pango::FontDescription fd("Monospace Bold 8");
            playhead_layout_->set_font_description(fd);
            playhead_tc_ = tc;
        }
        auto layout = playhead_layout_;
        int tw, th;
        layout->get_pixel_size(tw, th);
        const double bw = tw + 12;
        // Never cover a marker flag: sit beside the line, or under the ruler.
        std::vector<ui::Span> flags;
        for (const auto &f : marker_flags_)
            flags.push_back({f.first, f.first + f.second});
        const ui::BubblePlace bp = ui::place_playhead_bubble(px, bw, flags, canvas_.get_allocated_width());
        const double bl = std::round(bp.left);
        double top = 2;
        if (bp.side == ui::BubbleSide::Below)
            top = kRuler + 3;
        rounded_rect(cr, bl, top, bw, 17, 4);
        cr->set_source_rgb(ph.r, ph.g, ph.b);
        cr->fill();
        switch (bp.side) {
        case ui::BubbleSide::Centre:
            cr->move_to(px - 5, 18);
            cr->line_to(px + 5, 18);
            cr->line_to(px, 24);
            break;
        case ui::BubbleSide::Right:  // pointer on the left edge, toward the line
            cr->move_to(bl + 1, top + 4);
            cr->line_to(bl + 1, top + 13);
            cr->line_to(bl - 5, top + 8.5);
            break;
        case ui::BubbleSide::Left:  // pointer on the right edge
            cr->move_to(bl + bw - 1, top + 4);
            cr->line_to(bl + bw - 1, top + 13);
            cr->line_to(bl + bw + 5, top + 8.5);
            break;
        case ui::BubbleSide::Below:  // pointer on top, up to the ruler
            cr->move_to(px - 5, top + 1);
            cr->line_to(px + 5, top + 1);
            cr->line_to(px, top - 5);
            break;
        }
        cr->close_path();
        cr->fill();
        cr->set_source_rgb(1, 1, 1);
        cr->move_to(std::round(bl + (bw - tw) / 2.0), top + (17 - th) / 2.0);
        layout->show_in_cairo_context(cr);
        if (ripple) {
            theme::pill(cr, canvas_, bl + bw + 6, top, "Ripple", theme::kAccentHi, 7.5);
        }
    }

    // Drag box.
    if (drag_ == Drag::Box && drag_started_) {
        const auto acc = theme::kAccentHi;
        const double xa = std::min(box_x0_, box_x1_), ya = std::min(box_y0_, box_y1_);
        const double bw = std::fabs(box_x1_ - box_x0_), bh = std::fabs(box_y1_ - box_y0_);
        cr->rectangle(std::floor(xa) + 0.5, std::floor(ya) + 0.5, std::round(bw), std::round(bh));
        cr->set_source_rgba(acc.r, acc.g, acc.b, 0.12);
        cr->fill_preserve();
        cr->set_source_rgba(acc.r, acc.g, acc.b, 0.85);
        cr->set_line_width(1);
        std::vector<double> dash = {4, 3};
        cr->set_dash(dash, 0);
        cr->stroke();
        cr->unset_dash();
    }

    // Razor hint.
    if (tool_ == Tool::Razor && hover_clip_) {
        const double x = std::floor(x_of(pointer_time_)) + 0.5;
        if (const Track *t = p.track_of(hover_clip_))
            if (const Row *r = row_of(t->id)) {
                cr->set_source_rgb(1, 1, 1);
                cr->set_line_width(1);
                std::vector<double> dash = {3, 2};
                cr->set_dash(dash, 0);
                cr->move_to(x, r->y);
                cr->line_to(x, r->y + r->h);
                cr->stroke();
                cr->unset_dash();
            }
    }
}

void TimelineView::draw_empty(const Cairo::RefPtr<Cairo::Context> &cr, int w, int h) {
    // A dashed drop zone with a short hint.
    const double x0 = 14, y0 = kRuler + 10, bw = w - 28, bh = std::max(80.0, std::min(double(h), rows_.empty() ? 200.0 : double(rows_.back().y + rows_.back().h)) - y0 - 8);
    const auto a = theme::kAccentHi;
    rounded_rect(cr, x0, y0, bw, bh, 10);
    cr->set_source_rgba(a.r, a.g, a.b, 0.05);
    cr->fill_preserve();
    std::vector<double> dash = {7, 6};
    cr->set_dash(dash, 0);
    cr->set_source_rgba(a.r, a.g, a.b, 0.5);
    cr->set_line_width(1.5);
    cr->stroke();
    cr->unset_dash();
    const double cx = x0 + bw / 2, cy = y0 + bh / 2;
    cr->save();
    cr->translate(cx - 16, cy - 46);
    cr->set_source_rgb(a.r, a.g, a.b);
    glyph::draw(cr, "import", 32);
    cr->restore();
    theme::text(cr, canvas_, cx, cy + 2, "Drop clips here to start your timeline", 12, true, 0.93, 0.95, 0.97, 1, 'c');
    theme::text(cr, canvas_, cx, cy + 24, "or double-click a clip in the media bin to add it at the playhead", 9, false,
                0.62, 0.67, 0.73, 1, 'c');
}

void TimelineView::invalidate_label_layouts() {
    ruler_layouts_.clear();
    marker_layouts_.clear();
    layout_scale_ = canvas_.get_scale_factor();
}

void TimelineView::draw_ruler(const Cairo::RefPtr<Cairo::Context> &cr, int w) {
    if (layout_scale_ != canvas_.get_scale_factor())
        invalidate_label_layouts();
    const Project &p = editor_.project;
    const Rgb rb = mix(theme::kTimelineBg, {0, 0, 0}, 0.25);
    cr->set_source_rgb(rb.r, rb.g, rb.b);
    cr->rectangle(0, 0, w, kRuler);
    cr->fill();
    // In/out range.
    if (p.in_point >= 0 || p.out_point >= 0) {
        const double a = x_of(std::max<Micros>(0, p.in_point));
        const double b = x_of(p.out_point >= 0 ? p.out_point : p.duration());
        cr->set_source_rgba(theme::kAccent.r, theme::kAccent.g, theme::kAccent.b, 0.25);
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
    Pango::FontDescription fd("Monospace 7.5");
    for (double s = start; (s - hadj_->get_value()) * pps_ < w; s += step) {
        const double x = std::floor((s - hadj_->get_value()) * pps_) + 0.5;
        // Review-1 V4: ticks bright enough to read against the ruler.
        cr->set_source_rgba(1, 1, 1, 0.6);
        cr->set_line_width(1);
        cr->move_to(x, kRuler - 10);
        cr->line_to(x, kRuler);
        cr->stroke();
        cr->set_source_rgba(1, 1, 1, 0.32);
        for (int k = 1; k < 5; ++k) {
            const double xm = std::floor(x + k * step * pps_ / 5) + 0.5;
            cr->move_to(xm, kRuler - 4);
            cr->line_to(xm, kRuler);
        }
        cr->stroke();
        const std::string tick = tick_label(s, p.fps());
        auto &layout = ruler_layouts_[tick];
        if (!layout) {
            layout = canvas_.create_pango_layout(tick);
            layout->set_font_description(fd);
        }
        cr->move_to(x + 4, kRuler - 22);
        cr->set_source_rgb(0.72, 0.76, 0.82);
        layout->show_in_cairo_context(cr);
    }
    // Labelled marker flags (click one to rename it).
    marker_flags_.clear();
    Pango::FontDescription mf("Sans Bold 7.5");
    for (const auto &m : p.markers) {
        const double x = std::floor(x_of(m.time));
        auto &layout = marker_layouts_[m.name];
        if (!layout) {
            layout = canvas_.create_pango_layout(m.name);
            layout->set_font_description(mf);
        }
        int tw, th;
        layout->get_pixel_size(tw, th);
        const double fw = std::min(140, tw + 12);
        marker_flags_.push_back({x, fw});
        if (x + fw < 0 || x > w)
            continue;
        rounded_rect(cr, x, 3, fw, 14, 3);
        cr->set_source_rgb(theme::kMarker.r, theme::kMarker.g, theme::kMarker.b);
        cr->fill();
        cr->rectangle(x, 3, 1.5, kRuler - 3);
        cr->fill();
        layout->set_width(int((fw - 10) * PANGO_SCALE));
        layout->set_ellipsize(Pango::ELLIPSIZE_END);
        cr->set_source_rgb(0.2, 0.13, 0);
        cr->move_to(x + 6, 3 + (14 - th) / 2.0);
        layout->show_in_cairo_context(cr);
    }
    cr->set_source_rgba(0, 0, 0, 0.6);
    cr->rectangle(0, kRuler - 1, w, 1);
    cr->fill();
}

void TimelineView::draw_render_bar(const Cairo::RefPtr<Cairo::Context> &cr, int w) {
    const Project &p = editor_.project;
    render_bar_.clear();
    const double y = double(kRuler) - 3.0;
    for (const auto &tr : p.tracks) {
        if (!tr.picture() || tr.hidden)
            continue;
        for (const auto &c : tr.clips) {
            HeavyCache st = clip_heavy_cache(c, editor_.project.fps());
            if (st == HeavyCache::None)
                continue;
            if (st == HeavyCache::Missing) {
                stabilize_request(c);
                flow_request(c, editor_.project.fps());
            }
            st = clip_heavy_cache(c, editor_.project.fps());
            render_bar_[c.id] = int(st);
            const double x0 = x_of(c.start), x1 = x_of(c.end());
            if (x1 < 0 || x0 > w)
                continue;
            const double x = std::max(0.0, x0);
            const double ww = std::max(1.0, std::min(double(w), x1) - x);
            if (st == HeavyCache::Ready)
                cr->set_source_rgba(0.28, 0.78, 0.38, 0.95);
            else if (st == HeavyCache::Running)
                cr->set_source_rgba(0.95, 0.62, 0.18, 0.95);
            else
                cr->set_source_rgba(0.86, 0.22, 0.22, 0.95);
            cr->rectangle(x, y, ww, 3.0);
            cr->fill();
            if (st == HeavyCache::Running) {
                const double pr = std::clamp(clip_heavy_progress(c), 0.0, 1.0);
                cr->set_source_rgba(0.98, 0.86, 0.35, 0.95);
                cr->rectangle(x, y, ww * pr, 3.0);
                cr->fill();
            }
        }
    }
}

int TimelineView::render_bar_state(int clip_id) const {
    auto it = render_bar_.find(clip_id);
    return it == render_bar_.end() ? 0 : it->second;
}

void TimelineView::draw_clip(const Cairo::RefPtr<Cairo::Context> &cr, const Track &t, const Clip &c, const Row &r,
                             int audio_index) {
    const Project &p = editor_.project;
    const double x0 = x_of(c.start), x1 = x_of(c.end());
    const double y = r.y + 2, h = r.h - 7;
    const double cw = std::max(2.0, x1 - x0 - 1.5);
    const Rgb base = clip_color(t, c, audio_index);
    const bool sel = editor_.is_selected(c.id);
    const bool partner = !sel && c.link && editor_.is_selected(c.link);
    // Missing media stays in the bin (so it can be relinked), so being in the
    // bin says nothing about the file (review-1 B2).
    const bool offline = !c.path.empty() && !lve::is_sequence_path(c.path) && is_offline(c.path);
    const bool text = c.kind == ClipKind::Text;
    const bool audio = t.kind == TrackKind::Audio;
    const double canvas_w = canvas_.get_allocated_width();
    // Overlay pictures (picture-in-picture, logos) on upper tracks.
    const bool overlay_pic = !text && !audio && (t.kind == TrackKind::Overlay || !c.fit);

    const int alpha_q = int(std::lround(thumb_alpha(c.path) * 20.0));
    ClipBody &body = clip_bodies_[c.id];
    const std::uint64_t sig = clip_body_sig(c, t, cw, h, alpha_q, audio_index);
    const bool cache_hit = body.ready && body.surface && body.sig == sig && body.alpha_q == alpha_q &&
                           std::fabs(body.pps - pps_) < 1e-6 && std::fabs(body.cw - cw) < 0.4 && std::fabs(body.h - h) < 0.4;
    if (cache_hit) {
        cr->set_source(body.surface, std::floor(x0) - 1, std::floor(y) - 1);
        cr->paint();
    } else {
        ++clip_body_builds_;
        const int sx = int(std::floor(x0)) - 1;
        const int sy = int(std::floor(y)) - 1;
        const int sw = std::max(2, int(std::ceil(cw)) + 4);
        const int sh = std::max(2, int(std::ceil(h)) + 6);
        // Cairo image surfaces cannot exceed 32767 px. Very long clips at
        // max zoom paint straight onto the canvas instead of a giant cache.
        constexpr int kMaxClipBody = 16384;
        Cairo::RefPtr<Cairo::ImageSurface> body_surf;
        Cairo::RefPtr<Cairo::Context> dc_ref;
        bool caching = false;
        if (sw <= kMaxClipBody && sh <= kMaxClipBody) {
            try {
                body_surf = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, sw, sh);
                if (body_surf && cairo_surface_status(body_surf->cobj()) == CAIRO_STATUS_SUCCESS) {
                    dc_ref = Cairo::Context::create(body_surf);
                    dc_ref->translate(-sx, -sy);
                    caching = true;
                }
            } catch (const std::exception &) {
                caching = false;
                body_surf.clear();
                dc_ref.clear();
            }
        }
        if (!caching) {
            dc_ref = cr;
            body.ready = false;
            body.surface.clear();
        }
        // Cached bodies store the whole clip. The uncached path paints onto
        // the canvas, so decorations only need the visible span.
        const double vis_pad = 8.0;
        const double vis0 = caching ? x0 : std::max(x0, -vis_pad);
        const double vis1 = caching ? x1 : std::min(x1, canvas_w + vis_pad);

    // Soft drop shadow.
    rounded_rect(dc_ref, x0 + 0.5, y + 1.5, cw - 1, h - 1, 5);
    dc_ref->set_source_rgba(0, 0, 0, 0.35);
    dc_ref->fill();
    dc_ref->save();
    rounded_rect(dc_ref, x0, y, cw, h, 5);
    dc_ref->clip_preserve();
    auto grad = Cairo::LinearGradient::create(0, y, 0, y + h);
    const Rgb top = mix(base, {1, 1, 1}, 0.10), bot = mix(base, {0, 0, 0}, 0.22);
    grad->add_color_stop_rgb(0, top.r, top.g, top.b);
    grad->add_color_stop_rgb(1, bot.r, bot.g, bot.b);
    dc_ref->set_source(grad);
    dc_ref->fill();

    const double hh = text || h < 34 ? 0 : kLabel;  // label strip height
    // On a short overlay row the name sits beside the thumbnail, not on it.
    double name_skip = 0;
    // Thumbnails.
    if (!audio && !text && h > 20) {
        ThumbStrip info;
        auto pb = thumbs_for(c.path, info);
        if (pb && info.count > 0 && info.h > 0) {
            const double th = h - hh - 3;
            const double s = th / info.h;
            const double tw = info.w * s;
            if (overlay_pic) {
                // One thumbnail and a size note.
                dc_ref->set_source_rgba(0, 0, 0, 0.22);
                dc_ref->rectangle(x0, y + hh, cw, h - hh);
                dc_ref->fill();
                dc_ref->save();
                dc_ref->rectangle(x0 + 6, y + hh + 1.5, tw, th);
                dc_ref->clip();
                dc_ref->translate(x0 + 6, y + hh + 1.5);
                dc_ref->scale(s, s);
                dc_ref->set_source(pb, 0, 0);
                dc_ref->paint_with_alpha(thumb_alpha(c.path));
                dc_ref->restore();
                if (hh == 0)
                    name_skip = tw + 8;
                // Review-1 V2: the size note only when there's a row of its
                // own for it; a short row shows just the (clipped) name.
                if (hh > 0 && h - hh >= 18 && cw > tw + 60) {
                    char note[48];
                    if (c.fit)
                        std::snprintf(note, sizeof note, c.fill ? "Fills the frame" : "Fits the frame");
                    else
                        std::snprintf(note, sizeof note, "%d %% size", int(std::lround(c.xf.scale * 100)));
                    theme::text(dc_ref, canvas_, x0 + tw + 14, y + hh + (h - hh) / 2, note, 7.5, false, 1, 1, 1, 0.8, 'l',
                                cw - tw - 20);
                }
            } else {
                const double first = vis0;
                const double last = vis1;
                const double k0 = std::max(0.0, std::floor((first - x0 - 1) / (tw + 1)));
                const double alpha = thumb_alpha(c.path);
                // One clip for the visible strip, then a repeating pattern
                // per tile instead of save/clip/translate/scale/paint.
                dc_ref->save();
                dc_ref->rectangle(first, y + hh + 1.5, std::max(0.0, last - first), th);
                dc_ref->clip();
                auto pat = Cairo::SurfacePattern::create(pb);
                pat->set_filter(Cairo::FILTER_GOOD);
                for (double k = k0; x0 + 1 + k * (tw + 1) < last; k += 1) {
                    const double tx = x0 + 1 + k * (tw + 1);
                    const Micros src = c.kind == ClipKind::Image || c.hold > 0
                                           ? c.in
                                           : c.in + c.source_span(Micros((k * (tw + 1) + tw / 2) / pps_ * kSecond));
                    int idx = info.interval > 0 ? int(src / info.interval) : 0;
                    idx = std::clamp(idx, 0, info.count - 1);
                    Cairo::Matrix m = Cairo::identity_matrix();
                    m.translate(tx - idx * tw, y + hh + 1.5);
                    m.scale(s, s);
                    pat->set_matrix(m);
                    dc_ref->set_source(pat);
                    dc_ref->rectangle(tx, y + hh + 1.5, tw, th);
                    dc_ref->paint_with_alpha(alpha);
                }
                dc_ref->restore();
                dc_ref->set_source_rgba(0, 0, 0, 0.10);
                dc_ref->rectangle(x0, y + hh, cw, h - hh);
                dc_ref->fill();
            }
        } else if (h > 24 && !offline) {
            // Thumbnails not ready yet: a soft shimmer.
            const double phase = std::fmod(g_get_monotonic_time() / 1e6, 1.6) / 1.6;
            auto sh = Cairo::LinearGradient::create(x0 + (phase * 2 - 0.5) * cw, 0, x0 + (phase * 2 - 0.2) * cw, 0);
            sh->add_color_stop_rgba(0, 1, 1, 1, 0);
            sh->add_color_stop_rgba(0.5, 1, 1, 1, 0.10);
            sh->add_color_stop_rgba(1, 1, 1, 1, 0);
            dc_ref->set_source(sh);
            dc_ref->rectangle(x0, y + hh, cw, h - hh);
            dc_ref->fill();
            // One pending repaint for all shimmering clips, not one per
            // clip per draw.
            if (!shimmer_pending_) {
                shimmer_pending_ = true;
                auto alive = alive_;
                Glib::signal_timeout().connect_once(
                    [this, alive] {
                        if (!alive || !*alive)
                            return;
                        shimmer_pending_ = false;
                        redraw();
                    },
                    120);
            }
        }
    }
    // Waveform: tinted, mirrored, rounded bars.
    if (audio) {
        auto it = peaks_.find(c.path);
        if (it == peaks_.end())
            it = peaks_.emplace(c.path, editor_.analyzer.peaks(c.path)).first;
        const auto &pk = it->second;
        const double wtop = y + hh, wh = h - hh;
        const double mid = wtop + wh / 2 + 0.5;
        dc_ref->set_source_rgba(0, 0, 0, 0.16);
        dc_ref->rectangle(x0, wtop, cw, wh);
        dc_ref->fill();
        if (pk && !pk->empty()) {
            const double first = vis0;
            const double last = vis1;
            const double vol = std::min(1.5, c.volume) * std::pow(10.0, audio_gain_db(c) / 20.0);
            const Rgb tint = mix(base, {1, 1, 1}, 0.72);
            dc_ref->set_source_rgba(tint.r, tint.g, tint.b, 0.95);
            const double amp_max = wh / 2 - 3;
            const double start = x0 + 2 + std::floor(std::max(0.0, first - x0 - 2) / 3) * 3;
            // One path for the whole waveform; peaks are walked once with a
            // running max for the current 3 px zoom bucket.
            std::size_t cursor = 0;
            int run = 0;
            dc_ref->begin_new_path();
            for (double x = start; x < last - 1; x += 3) {
                const Micros a = c.in + c.source_span(Micros((x - x0) / pps_ * kSecond));
                const Micros b = c.in + c.source_span(Micros((x + 3 - x0) / pps_ * kSecond));
                std::size_t ia = std::size_t(std::max<Micros>(0, a) * Analyzer::kPeaksPerSecond / kSecond);
                std::size_t ib = std::size_t(std::max<Micros>(0, b) * Analyzer::kPeaksPerSecond / kSecond) + 1;
                ib = std::min(ib, pk->size());
                ia = std::min(ia, pk->size());
                if (ia < cursor) {
                    cursor = ia;
                    run = 0;
                }
                while (cursor < ib) {
                    run = std::max<int>(run, (*pk)[cursor]);
                    ++cursor;
                }
                const double bh = std::max(0.8, std::min(1.0, run / 255.0 * vol) * amp_max);
                rounded_rect(dc_ref, x, mid - bh, 2, bh * 2, 1);
                run = 0;
            }
            dc_ref->fill();
        }
        // Volume line: centre of the clip is 100 %, top is 200 %. With
        // volume points it follows them (and the fades) exactly as it plays.
        auto line_y = [&](double v) { return wtop + wh * (1 - std::clamp(v, 0.0, 2.0) / 2); };
        dc_ref->set_source_rgba(1, 0.85, 0.35, 0.85);
        dc_ref->set_line_width(1.2);
        if (c.has_keys("volume")) {
            const bool fades = c.effect("afade") != nullptr;
            const double a = vis0, b = vis1;
            bool first = true;
            for (double x = a; x <= b + 1.9; x += 2) {
                const double xx = std::min(x, b);
                const Micros tt = time_at(xx);
                double v = c.key_value("volume", tt, c.volume);
                if (fades)
                    v *= audio_fade_gain(c, tt - c.start);
                if (first)
                    dc_ref->move_to(xx, line_y(v));
                else
                    dc_ref->line_to(xx, line_y(v));
                first = false;
            }
            dc_ref->stroke();
            for (const Key &k : c.keys.at("volume")) {
                const Micros kt = c.key_to_timeline(k.t);
                if (kt < c.start || kt > c.end())
                    continue;
                dc_ref->arc(x_of(kt), line_y(k.v), 3.5, 0, 2 * M_PI);
                dc_ref->set_source_rgba(1, 0.85, 0.35, 1);
                dc_ref->fill_preserve();
                dc_ref->set_source_rgba(0.1, 0.08, 0.02, 0.9);
                dc_ref->set_line_width(1);
                dc_ref->stroke();
            }
        } else {
            const double vy = line_y(c.volume);
            double fin = 0, fout = 0;
            if (const Effect *f = c.effect("afade")) {
                fin = effect_value(*f, "in") * pps_;
                fout = effect_value(*f, "out") * pps_;
            }
            dc_ref->move_to(x0, fin > 0 ? wtop + wh : vy);
            dc_ref->line_to(x0 + fin, vy);
            dc_ref->line_to(x1 - fout, vy);
            dc_ref->line_to(x1, fout > 0 ? wtop + wh : vy);
            dc_ref->stroke();
        }
    }
    // Keyframe diamonds for picture properties, along the bottom edge.
    if (!audio && !c.keys.empty()) {
        std::set<Micros> times;
        for (const auto &kv : c.keys)
            for (const Key &k : kv.second) {
                const Micros kt = c.key_to_timeline(k.t);
                if (kt >= c.start && kt <= c.end())
                    times.insert(kt);
            }
        for (Micros kt : times) {
            const double kx = std::clamp(x_of(kt), x0 + 6, x0 + cw - 6), ky = y + h - 6;
            const bool picked = key_clip_ == c.id && std::llabs(key_time_ - kt) <= p.frame_time(1) / 2;
            const bool hot = hover_key_clip_ == c.id && std::fabs(x_of(pointer_time_) - kx) < 8;
            const double s = picked ? 5.5 : 4;
            dc_ref->move_to(kx, ky - s);
            dc_ref->line_to(kx + s, ky);
            dc_ref->line_to(kx, ky + s);
            dc_ref->line_to(kx - s, ky);
            dc_ref->close_path();
            if (picked) {
                dc_ref->set_source_rgba(0.22, 0.95, 0.45, 1);
                dc_ref->fill_preserve();
                dc_ref->set_source_rgba(1, 1, 1, 0.95);
                dc_ref->set_line_width(1.6);
            } else {
                dc_ref->set_source_rgba(1, 0.85, 0.35, hot ? 1 : 0.95);
                dc_ref->fill_preserve();
                dc_ref->set_source_rgba(0.1, 0.08, 0.02, 0.9);
                dc_ref->set_line_width(hot ? 1.4 : 1);
            }
            dc_ref->stroke();
        }
    }
    // Fade shapes for picture fades.
    if (!audio)
        if (const Effect *f = c.effect("fade")) {
            const double fin = effect_value(*f, "in") * pps_, fout = effect_value(*f, "out") * pps_;
            dc_ref->set_source_rgba(0, 0, 0, 0.35);
            if (fin > 1) {
                dc_ref->move_to(x0, y + hh);
                dc_ref->line_to(x0 + fin, y + hh);
                dc_ref->line_to(x0, y + h);
                dc_ref->close_path();
                dc_ref->fill();
            }
            if (fout > 1) {
                dc_ref->move_to(x1, y + hh);
                dc_ref->line_to(x1 - fout, y + hh);
                dc_ref->line_to(x1, y + h);
                dc_ref->close_path();
                dc_ref->fill();
            }
        }
    // Transition in: a light wedge with its kind.
    if (c.transition > 0 && p.previous_adjacent(c.id)) {
        const double tw = c.transition / double(kSecond) * pps_;
        const Micros lead = p.transition_lead(c);
        dc_ref->set_source_rgba(1, 1, 1, 0.20);
        if (lead > 0) {
            // Played before the cut (the clip before has no media to spare):
            // the wedge sits on the end of the clip before.
            dc_ref->save();
            dc_ref->reset_clip();
            const double lx = x_of(c.start - lead);
            dc_ref->move_to(lx, y + h);
            dc_ref->line_to(x0, y + hh);
            dc_ref->line_to(x0, y + h);
            dc_ref->close_path();
            dc_ref->fill();
            dc_ref->restore();
        } else {
            dc_ref->move_to(x0, y + hh);
            dc_ref->line_to(x0 + tw, y + hh);
            dc_ref->line_to(x0, y + h);
            dc_ref->close_path();
            dc_ref->fill();
        }
        if (tw > 34 && h > 30) {
            static const char *kShort[] = {"Fade", "Dip", "Dip", "Wipe", "Slide"};
            const int ti = std::clamp(int(c.transition_type), 0, kTransitionTypes - 1);
            theme::text(dc_ref, canvas_, x0 + 4, y + h - 9, kShort[ti], 7, true, 1, 1, 1, 0.9, 'l', tw - 6);
        }
    }
    if (offline) {
        dc_ref->set_source_rgba(0.75, 0.15, 0.15, 0.55);
        dc_ref->rectangle(x0, y, cw + 1, h);
        dc_ref->fill();
    }
    // Name: label strip on media, the title's own text on text clips.
    std::string name = c.name;
    if (offline)
        name += "  (media offline)";
    if (c.xf.opacity < 0.999 && !audio) {
        char op[32];
        std::snprintf(op, sizeof op, "  \u00b7 %d %%", int(std::lround(c.xf.opacity * 100)));
        name += op;
    }
    const double lx0 = x0;
    if (hh > 0) {
        dc_ref->set_source_rgba(0, 0, 0, 0.34);
        dc_ref->rectangle(x0, y, cw, hh);
        dc_ref->fill();
        double lx = lx0 + 7;
        if (audio && cw > 30) {
            dc_ref->save();
            dc_ref->translate(lx - 1, y + 2.5);
            dc_ref->set_source_rgba(1, 1, 1, 0.85);
            glyph::draw(dc_ref, audio_index == 1 ? "music" : "speaker", 12);
            dc_ref->restore();
            lx += 15;
        }
        double right = 8;
        if (c.link && cw > 40) {
            dc_ref->save();
            dc_ref->translate(x0 + cw - 18, y + 2.5);
            dc_ref->set_source_rgba(1, 1, 1, 0.85);
            glyph::draw(dc_ref, "link", 13);
            dc_ref->restore();
            right += 16;
        }
        if (!c.effects.empty() && !audio && cw > 60) {
            dc_ref->save();
            dc_ref->translate(x0 + cw - right - 12, y + 3);
            dc_ref->set_source_rgba(1, 1, 1, 0.85);
            glyph::draw(dc_ref, "sparkle", 11);
            dc_ref->restore();
            right += 14;
        }
        const double avail = x0 + cw - right - lx;
        if (avail > 8)
            theme::text(dc_ref, canvas_, lx, y + hh / 2 + 0.5, name, 8, true, 1, 1, 1, 0.98, 'l', avail);
    } else if (text) {
        // Title clips show their text.
        std::string line = c.text.text.substr(0, c.text.text.find('\n'));
        if (line.empty())
            line = c.name;
        if (cw > 26) {
            dc_ref->save();
            dc_ref->translate(lx0 + 6, y + h / 2 - 7);
            dc_ref->set_source_rgba(0.2, 0.13, 0, 0.9);
            glyph::draw(dc_ref, "title", 14);
            dc_ref->restore();
            theme::text(dc_ref, canvas_, lx0 + 24, y + h / 2 + 0.5, line, 8.5, true, 0.18, 0.11, 0, 1, 'l',
                        std::max(4.0, x0 + cw - lx0 - 30));
        }
    } else if (cw > 16) {
        const double nx = std::max(lx0, x0 + name_skip) + 5;
        const double avail = x0 + cw - nx - 3;
        if (avail > 12)
            theme::text(dc_ref, canvas_, nx, y + h / 2, name, 7.5, true, 1, 1, 1, 0.95, 'l', avail);
    }
    dc_ref->restore();
    // Rim.
    rounded_rect(dc_ref, x0 + 0.5, y + 0.5, cw - 1, h - 1, 5);
    dc_ref->set_line_width(1);
    dc_ref->set_source_rgba(1, 1, 1, 0.16);
    dc_ref->stroke();
        if (caching) {
            body.surface = body_surf;
            body.pps = pps_;
            body.cw = cw;
            body.h = h;
            body.sig = sig;
            body.alpha_q = alpha_q;
            body.ready = true;
            cr->set_source(body.surface, sx, sy);
            cr->paint();
        }
    }

    // Fade handles: knobs on the top corners of the selected or hovered
    // clip. Drag one in to fade in or out; the shape shows the fade.
    if ((sel || hover_clip_ == c.id) && x1 - x0 >= 44 && !t.locked) {
        double ix, ox, cy;
        fade_handles(c, r, &ix, &ox, &cy);
        for (double hx : {ix, ox}) {
            cr->arc(hx, cy, 4.5, 0, 2 * M_PI);
            cr->set_source_rgba(0.08, 0.08, 0.1, 0.9);
            cr->fill_preserve();
            cr->set_source_rgba(1, 1, 1, 0.95);
            cr->set_line_width(1.4);
            cr->stroke();
        }
    }

    // Speed and freeze frame badges.
    if ((c.speed != 1.0 || c.hold > 0) && cw > 60) {
        char buf[32];
        if (c.hold > 0)
            std::snprintf(buf, sizeof buf, "❄ Freeze");
        else
            std::snprintf(buf, sizeof buf, "%d%%", int(std::lround(c.speed * 100)));
        const double bx = std::min(x1, canvas_w) - (c.hold > 0 ? 50 : 44);
        theme::pill(cr, canvas_, std::max(bx, std::max(x0, 0.0) + 4), y + h - 19, buf, {1.0, 0.82, 0.45}, 7.5);
    }

    // Out-of-sync badge for a split pair (J and L cuts).
    if (!c.link && c.pair && audio && c.speed == 1.0) {
        if (const Clip *v = p.clip(c.pair)) {
            const Micros off = (c.start - c.in) - (v->start - v->in);
            if (std::llabs(off) >= p.frame_time(1)) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%+.1f s", double(off) / kSecond);
                theme::pill(cr, canvas_, std::max(x0, 0.0) + 4, y + h - 19, buf, {1.0, 0.62, 0.55}, 7.5);
            }
        }
    }

    const auto acc = theme::kAccentHi;
    // Selection: neon ring with a soft glow and trim handles; the linked
    // partner gets a dashed outline.
    if (sel) {
        // The ring fades in over about 140 ms after a new selection.
        const double fa = sel_tick_ ? ease_out((g_get_monotonic_time() - sel_t0_) / 140000.0) : 1.0;
        for (auto [i, a] : {std::pair<double, double>{4, 0.08}, {3, 0.12}, {2, 0.20}}) {
            rounded_rect(cr, x0 - i + 0.5, y - i + 0.5, cw + 2 * i - 1, h + 2 * i - 1, 5 + i);
            cr->set_source_rgba(acc.r, acc.g, acc.b, a * fa);
            cr->set_line_width(1.5);
            cr->stroke();
        }
        rounded_rect(cr, x0 + 0.5, y + 0.5, cw - 1, h - 1, 5);
        cr->set_source_rgba(acc.r, acc.g, acc.b, fa);
        cr->set_line_width(2);
        cr->stroke();
        if (cw > 20)
            for (double gx : {x0 + 1, x0 + cw - 6}) {
                rounded_rect(cr, gx, y + h / 2 - 9, 5, 18, 2.5);
                cr->set_source_rgba(acc.r, acc.g, acc.b, fa);
                cr->fill();
                cr->set_source_rgba(0, 0, 0, 0.55);
                cr->rectangle(gx + 2, y + h / 2 - 4, 1, 8);
                cr->fill();
            }
    } else if (partner) {
        rounded_rect(cr, x0 + 1, y + 1, cw - 2, h - 2, 4);
        cr->set_source_rgba(1, 1, 1, 0.75);
        cr->set_line_width(1.2);
        std::vector<double> dash = {4, 3};
        cr->set_dash(dash, 0);
        cr->stroke();
        cr->unset_dash();
    }
    // Edge hover glow (trim affordance).
    if (hover_clip_ == c.id && hover_edge_ != 0 && tool_ != Tool::Razor && drag_ == Drag::None) {
        const double ex = hover_edge_ < 0 ? x0 : x0 + cw - 3;
        auto g = Cairo::LinearGradient::create(hover_edge_ < 0 ? x0 : x0 + cw, 0, hover_edge_ < 0 ? x0 + 14 : x0 + cw - 14, 0);
        g->add_color_stop_rgba(0, acc.r, acc.g, acc.b, 0.45);
        g->add_color_stop_rgba(1, acc.r, acc.g, acc.b, 0);
        cr->set_source(g);
        cr->rectangle(hover_edge_ < 0 ? x0 : x0 + cw - 14, y, 14, h);
        cr->fill();
        cr->set_source_rgb(acc.r, acc.g, acc.b);
        cr->rectangle(ex, y + 2, 3, h - 4);
        cr->fill();
    } else if (hover_clip_ == c.id && !sel && tool_ == Tool::Select && drag_ == Drag::None) {
        rounded_rect(cr, x0 + 0.5, y + 0.5, cw - 1, h - 1, 5);
        cr->set_source_rgba(1, 1, 1, 0.45);
        cr->set_line_width(1.5);
        cr->stroke();
    }
    // Settle ring after a drop.
    if (settle_clip_ == c.id) {
        const double t = (g_get_monotonic_time() - settle_t0_) / 180000.0;
        if (t < 1) {
            const double grow = 2 + 6 * ease_out(t);
            rounded_rect(cr, x0 - grow, y - grow, cw + 2 * grow, h + 2 * grow, 5 + grow);
            cr->set_source_rgba(acc.r, acc.g, acc.b, 0.5 * (1 - t));
            cr->set_line_width(2);
            cr->stroke();
        }
    }
}

void TimelineView::clear_key_selection() {
    key_clip_ = 0;
    key_time_ = -1;
    key_prop_.clear();
}

void TimelineView::set_compact(bool on) {
    if (compact_ == on)
        return;
    compact_ = on;
    minimap_.set_visible(!on);
    layout();
    rebuild_headers();
}

void TimelineView::abort_drag() {
    if (drag_ == Drag::None && !drag_started_)
        return;
    drag_ = Drag::None;
    drag_started_ = false;
    drag_clip_ = 0;
    drag_orig_start_ = -1;
    drag_bubble_.clear();
    snap_guide_ = -1;
    snap_label_.clear();
    drag_base_ = Project();
    if (editor_.dragging())
        editor_.cancel_drag();
    redraw();
}

void TimelineView::begin_test_drag(int clip_id) {
    drag_clip_ = clip_id;
    drag_base_ = editor_.project;
    drag_started_ = true;
    drag_ = Drag::Move;
    editor_.begin_drag("Move clip");
}

bool TimelineView::jump_key(int dir) {
    const Clip *c = editor_.project.clip(editor_.selected());
    if (!c)
        return false;
    const Micros t = dir < 0 ? c->prev_key_time(editor_.playhead()) : c->next_key_time(editor_.playhead());
    if (t < 0)
        return false;
    key_clip_ = c->id;
    key_time_ = t;
    const Track *tr = editor_.project.track_of(c->id);
    key_prop_ = (tr && tr->kind == TrackKind::Audio) ? "volume" : "";
    editor_.set_playhead(t);
    signal_seek.emit(t);
    ensure_visible(t);
    signal_hint.emit(dir < 0 ? "Previous keyframe" : "Next keyframe");
    redraw();
    return true;
}

bool TimelineView::delete_selected_key() {
    if (!has_key_selection())
        return false;
    const int id = key_clip_;
    const Micros t = key_time_;
    const std::string prop = key_prop_;
    const bool ok = editor_.edit("Delete keyframe", [&](Project &p) {
        if (prop.empty())
            return p.remove_keys_at(id, t);
        Clip *c = p.clip(id);
        if (!c || !p.editable(id))
            return false;
        if (!c->remove_key(prop, t, p.frame_time(1) / 2))
            return false;
        p.touch();
        return true;
    });
    if (ok) {
        clear_key_selection();
        signal_hint.emit("Keyframe deleted");
    }
    return ok;
}

bool TimelineView::add_key_at(int clip, Micros t) {
    bool ok = false;
    editor_.edit("Add keyframe", [&](Project &p) {
        ok = p.add_keys_at(clip, t);
        return ok;
    });
    if (ok) {
        editor_.select(clip);
        key_clip_ = clip;
        const Clip *c = editor_.project.clip(clip);
        key_time_ = c ? editor_.project.frame_floor(std::clamp(t, c->start, std::max(c->start, c->end() - 1))) : t;
        signal_hint.emit("Keyframe added");
        redraw();
    }
    return ok;
}

bool TimelineView::add_key_at_playhead() {
    int id = editor_.selected();
    if (!id) {
        // The clip under the playhead on the first unlocked picture or audio track.
        for (const auto &tr : editor_.project.tracks) {
            if (tr.locked)
                continue;
            for (const auto &c : tr.clips)
                if (c.covers(editor_.playhead())) {
                    id = c.id;
                    break;
                }
            if (id)
                break;
        }
    }
    if (!id)
        return false;
    return add_key_at(id, editor_.playhead());
}

// ---------------------------------------------------------------- input

bool TimelineView::on_press(GdkEventButton *e) {
    canvas_.grab_focus();
    pointer_time_ = std::max<Micros>(0, time_at(e->x));
    if (e->type == GDK_2BUTTON_PRESS && e->button == 1) {
        // Volume points: double-click a point to remove it, the line to add one.
        int idx = -1;
        if (const int vid = volume_point_at(e->x, int(e->y), &idx)) {
            drag_ = Drag::None;
            editor_.edit("Remove volume point", [&](Project &p) {
                Clip *c = p.clip(vid);
                if (!c || !p.editable(vid) || !c->has_keys("volume"))
                    return false;
                auto &k = c->keys["volume"];
                if (idx >= int(k.size()))
                    return false;
                k.erase(k.begin() + idx);
                if (k.empty()) {
                    c->keys.erase("volume");
                }
                p.touch();
                return true;
            });
            signal_hint.emit("Volume point removed");
            return true;
        }
        if (const int vid = volume_line_at(e->x, int(e->y))) {
            drag_ = Drag::None;
            const Micros t = editor_.project.frame_floor(time_at(e->x));
            editor_.edit("Add volume point", [&](Project &p) {
                Clip *c = p.clip(vid);
                if (!c || !p.editable(vid))
                    return false;
                // The first point keeps the clip's level everywhere else.
                if (!c->has_keys("volume")) {
                    c->set_key("volume", c->start, c->volume, 0);
                    c->set_key("volume", std::max(c->start, c->end() - 1), c->volume, 0);
                }
                c->set_key("volume", t, c->key_value("volume", t, c->volume), p.frame_time(1) / 2);
                p.touch();
                return true;
            });
            signal_hint.emit("Volume point added: drag it up or down; double-click it to remove it");
            return true;
        }
        int edge;
        if (int id = clip_at(e->x, int(e->y), &edge))
            signal_clip_activate.emit(id);
        return true;
    }
    if (e->type != GDK_BUTTON_PRESS)
        return true;
    if (e->y < kRuler) {
        if (e->button == 1) {
            const int mi = marker_flag_at(e->x, e->y);
            if (mi >= 0) {
                rename_marker(std::size_t(mi), e->x);
                return true;
            }
            drag_ = Drag::Scrub;
            if (theme::animations()) {
                glide_from_ = double(editor_.playhead()) / kSecond;
                start_tick(glide_tick_, glide_t0_, 150);
            }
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
    if (e->button == 1 && tool_ == Tool::Select && !(e->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK))) {
        Micros kt = -1;
        if (const int kid = key_diamond_at(e->x, int(e->y), &kt)) {
            editor_.select(kid);
            key_clip_ = kid;
            key_time_ = kt;
            key_prop_.clear();
            drag_clip_ = kid;
            drag_key_from_ = kt;
            drag_x0_ = e->x;
            drag_y0_ = int(e->y);
            drag_base_ = editor_.project;
            drag_started_ = false;
            drag_bubble_.clear();
            drag_ = Drag::Key;
            signal_seek.emit(kt);
            signal_hint.emit("Keyframe selected: drag to retime, Del to remove");
            redraw();
            return true;
        }
        int idx = -1;
        int vid = volume_point_at(e->x, int(e->y), &idx);
        Project base = editor_.project;
        if (!vid) {
            // Grabbing an animated line anywhere makes a new point there.
            const int lid = volume_line_at(e->x, int(e->y));
            if (lid && base.clip(lid)->has_keys("volume")) {
                Clip *c = base.clip(lid);
                const Micros t = base.frame_floor(time_at(e->x));
                c->set_key("volume", t, c->key_value("volume", t, c->volume), base.frame_time(1) / 2);
                const auto &k = c->keys.at("volume");
                const Micros kt = c->key_time(t);
                for (std::size_t i = 0; i < k.size(); ++i)
                    if (std::llabs(k[i].t - kt) <= c->source_span(base.frame_time(1)))
                        idx = int(i);
                vid = idx >= 0 ? lid : 0;
            }
        }
        if (vid) {
            editor_.select(vid);
            if (const Clip *vc = editor_.project.clip(vid); vc && vc->has_keys("volume") && idx >= 0 &&
                                                           idx < int(vc->keys.at("volume").size())) {
                key_clip_ = vid;
                key_time_ = vc->key_to_timeline(vc->keys.at("volume")[std::size_t(idx)].t);
                key_prop_ = "volume";
            }
            drag_clip_ = vid;
            drag_key_ = idx;
            drag_x0_ = e->x;
            drag_y0_ = int(e->y);
            drag_base_ = base;
            drag_started_ = false;
            drag_bubble_.clear();
            drag_ = Drag::VolPoint;
            return true;
        }
        int side = 0;
        if (const int fid = fade_handle_at(e->x, int(e->y), &side)) {
            editor_.select(fid);
            drag_clip_ = fid;
            drag_x0_ = e->x;
            drag_y0_ = int(e->y);
            drag_base_ = editor_.project;
            drag_started_ = false;
            drag_bubble_.clear();
            drag_ = side < 0 ? Drag::FadeIn : Drag::FadeOut;
            return true;
        }
    }
    int edge = 0;
    const int id = clip_at(e->x, int(e->y), &edge);
    if (e->button == 3) {
        Micros kt = -1;
        if (const int kid = key_diamond_at(e->x, int(e->y), &kt)) {
            editor_.select(kid);
            key_clip_ = kid;
            key_time_ = kt;
            key_prop_.clear();
            signal_key_menu.emit(kid, kt, e);
            redraw();
            return true;
        }
        if (id) {
            // Keep a multi-selection when right-clicking one of its clips.
            if (!editor_.is_selected(id))
                editor_.select(id);
            clear_key_selection();
            signal_clip_menu.emit(id, e);
            return true;
        }
        if (const Row *r = row_at(int(e->y))) {
            Micros a = 0, b = 0;
            if (editor_.project.gap_at(r->track, pointer_time_, &a, &b))
                signal_gap_menu.emit(r->track, pointer_time_, e);
        }
        return true;
    }
    if (e->button != 1)
        return true;
    const bool ctrl = e->state & GDK_CONTROL_MASK;
    const bool shift = e->state & GDK_SHIFT_MASK;
    if (!id) {
        // Clicking empty space moves the playhead there, like the ruler;
        // dragging draws a selection box.
        box_before_ = (ctrl || shift) ? editor_.selection() : std::vector<int>{};
        if (!ctrl && !shift)
            editor_.select(0);
        clear_key_selection();
        signal_seek.emit(editor_.project.frame_floor(pointer_time_));
        drag_ = Drag::Box;
        box_x0_ = box_x1_ = e->x;
        box_y0_ = box_y1_ = e->y;
        drag_x0_ = e->x;
        drag_y0_ = int(e->y);
        drag_started_ = false;
        return true;
    }
    if (tool_ == Tool::Select && ctrl) {
        editor_.toggle_select(id);
        return true;
    }
    if (tool_ == Tool::Select && shift && editor_.selected() && editor_.selected() != id) {
        // Range: every clip between the primary and this one, on the tracks
        // between them.
        const Project &p = editor_.project;
        const Clip *a = p.clip(editor_.selected());
        const Clip *b = p.clip(id);
        const Row *ra = row_of(p.track_of(a->id)->id);
        const Row *rb = row_of(p.track_of(b->id)->id);
        const Micros t0 = std::min(a->start, b->start), t1 = std::max(a->end(), b->end());
        const int y0 = std::min(ra->y, rb->y), y1 = std::max(ra->y, rb->y);
        std::vector<int> ids = editor_.selection();
        for (const auto &r : rows_) {
            if (r.y < y0 || r.y > y1)
                continue;
            for (const auto &c : p.track(r.track)->clips)
                if (c.start < t1 && c.end() > t0)
                    ids.push_back(c.id);
        }
        editor_.select_set(ids, id);
        return true;
    }
    if (tool_ == Tool::Razor) {
        const Micros t = editor_.project.frame_floor(snapping ? snap(pointer_time_, {}, nullptr) : pointer_time_);
        const bool with = linked && !(e->state & GDK_MOD1_MASK);
        editor_.edit("Split clip", [&](Project &p) { return p.split(id, t, with) != 0; });
        return true;
    }
    if (tool_ == Tool::Trim) {
        const Project &p = editor_.project;
        Drag mode = Drag::None;
        int target = id;
        if (edge > 0 && p.next_adjacent(id)) {
            mode = Drag::Roll;
        } else if (edge < 0 && p.previous_adjacent(id)) {
            mode = Drag::Roll;
            target = p.previous_adjacent(id)->id;
        } else if (edge == 0) {
            mode = (e->state & GDK_SHIFT_MASK) ? Drag::Slide : Drag::Slip;
        }
        if (mode != Drag::None) {
            editor_.select(id);
            if (!p.editable(target)) {
                signal_hint.emit("That track is locked.");
                return true;
            }
            drag_ = mode;
            drag_clip_ = target;
            drag_x0_ = e->x;
            drag_y0_ = int(e->y);
            drag_base_ = editor_.project;
            drag_started_ = false;
            drag_bubble_.clear();
            trim_mode_ = mode;
            trim_clip_ = target;
            return true;
        }
        // An outer edge (nothing to roll into): an ordinary trim.
    }
    const bool group = editor_.is_selected(id) && editor_.selection().size() > 1;
    if (!group)
        editor_.select(id);
    else
        editor_.select_set(editor_.selection(), id);
    clear_key_selection();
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
    drag_orig_start_ = c->start;
    drag_orig_track_ = t->id;
    drag_bubble_.clear();
    if (edge < 0)
        drag_ = Drag::TrimIn;
    else if (edge > 0)
        drag_ = Drag::TrimOut;
    else
        drag_ = Drag::Move;
    if (drag_ == Drag::Move && group) {
        drag_ = Drag::MoveMany;
        drag_many_ = editor_.selection();
        return true;
    }
    // Audio volume line.
    if (drag_ == Drag::Move && t->kind == TrackKind::Audio) {
        const Row *r = row_of(t->id);
        const double top = r->y + 2 + kLabel, wh = r->h - 7 - kLabel;
        const double vy = top + wh * (1 - std::clamp(c->volume, 0.0, 2.0) / 2);
        if (std::fabs(e->y - vy) <= 4)
            drag_ = Drag::Volume;
    }
    return true;
}

void TimelineView::apply_drag(double x, int y, guint state) {
    if (drag_base_.sequence_id != editor_.project.sequence_id) {
        abort_drag();
        return;
    }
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
    if (!snap_from_drag_)
        capture_snap_points(exclude);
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
        drag_bubble_ = "Starts " + format_time(start, tmp.fps());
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
        Micros new_in;
        if (base->hold > 0) {
            // A freeze frame: the edge sets how long it holds.
            start = std::min(start, base->end() - tmp.frame_time(1));
            new_in = base->in + (start - base->start);
        } else {
            new_in = base->in + base->source_span(start - base->start);
            if (base->kind == ClipKind::Media)
                new_in = std::max<Micros>(0, new_in);
            new_in = std::min(new_in, base->out - base->source_span(tmp.frame_time(1)));
        }
        ok = tmp.trim_in(drag_clip_, new_in, with);
        std::snprintf(label, sizeof label, "Start %s, length %s", format_time(tmp.clip(drag_clip_)->start, tmp.fps()).c_str(),
                      format_time(tmp.clip(drag_clip_)->duration(), tmp.fps()).c_str());
        signal_hint.emit(label);
        {
            const double d = double(tmp.clip(drag_clip_)->start - base->start) / kSecond;
            char b2[64];
            std::snprintf(b2, sizeof b2, "%+.1f s \u00b7 length %s", d,
                          format_time(tmp.clip(drag_clip_)->duration(), tmp.fps()).c_str());
            drag_bubble_ = b2;
        }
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
        Micros new_out;
        if (base->hold > 0) {
            end = std::max(tmp.frame_floor(end), base->start + tmp.frame_time(1));
            new_out = base->out + (end - base->end());
        } else {
            new_out = base->out + base->source_span(tmp.frame_floor(end) - base->end());
            if (base->kind == ClipKind::Media && base->source_length > 0)
                new_out = std::min(new_out, base->source_length);
            new_out = std::max(new_out, base->in + base->source_span(tmp.frame_time(1)));
        }
        const bool rip = ripple || (state & GDK_SHIFT_MASK);
        ok = tmp.trim_out(drag_clip_, new_out, with, rip);
        std::snprintf(label, sizeof label, "%sLength %s", rip ? "Ripple trim \u00b7 " : "",
                      format_time(tmp.clip(drag_clip_)->duration(), tmp.fps()).c_str());
        signal_hint.emit(label);
        {
            const double d = double(tmp.clip(drag_clip_)->end() - base->end()) / kSecond;
            char b2[64];
            std::snprintf(b2, sizeof b2, "%+.1f s \u00b7 length %s", d,
                          format_time(tmp.clip(drag_clip_)->duration(), tmp.fps()).c_str());
            drag_bubble_ = b2;
            if (rip)
                drag_bubble_ += " \u00b7 Ripple";
        }
        break;
    }
    case Drag::Key: {
        Micros t = tmp.frame_floor(drag_key_from_ + dt);
        bool s = false;
        const Micros st = snap(t, exclude, &s);
        if (s) {
            t = st;
            snap_guide_ = st;
        }
        t = tmp.frame_floor(std::clamp(t, base->start, std::max(base->start, base->end() - 1)));
        ok = tmp.move_keys_at(drag_clip_, drag_key_from_, t) || t == drag_key_from_;
        if (ok) {
            key_clip_ = drag_clip_;
            key_time_ = t;
            if (drag_ == Drag::VolPoint)
                key_prop_ = "volume";
        }
        std::snprintf(label, sizeof label, "Keyframe at %s", format_time(t, tmp.fps()).c_str());
        signal_hint.emit(label);
        drag_bubble_ = label;
        break;
    }
    case Drag::Roll:
    case Drag::Slip:
    case Drag::Slide: {
        // Whole frames only.
        const Micros f = tmp.frame_time(1);
        const std::int64_t frames = std::llround(double(dt) / double(f));
        const Micros delta = tmp.frame_time(std::llabs(frames)) * (frames < 0 ? -1 : 1);
        if (frames == 0) {
            ok = true;
        } else if (drag_ == Drag::Roll) {
            ok = tmp.roll(drag_clip_, delta, with);
        } else if (drag_ == Drag::Slip) {
            // Dragging right shows earlier media, as if pulling the film.
            ok = tmp.slip(drag_clip_, -base->source_span(delta), with);
        } else {
            ok = tmp.slide(drag_clip_, delta, with);
        }
        const char *what = drag_ == Drag::Roll ? "Roll" : drag_ == Drag::Slip ? "Slip" : "Slide";
        std::snprintf(label, sizeof label, "%s %+lld frames%s", what, static_cast<long long>(frames),
                      ok ? "" : " (no more media)");
        signal_hint.emit(label);
        drag_bubble_ = label;
        emit_trim_view(ok ? tmp : editor_.project, drag_, drag_clip_);
        break;
    }
    case Drag::VolPoint: {
        Clip *c = tmp.clip(drag_clip_);
        if (!c->has_keys("volume") || drag_key_ < 0 || drag_key_ >= int(c->keys["volume"].size()))
            break;
        auto &k = c->keys["volume"];
        const Row *r = row_of(drag_base_.track_of(drag_clip_)->id);
        double top, wh;
        volume_band(*r, &top, &wh);
        const Key &b0 = base->keys.at("volume")[std::size_t(drag_key_)];
        double v = std::clamp(b0.v - (y - drag_y0_) / wh * 2.0, 0.0, 2.0);
        v = std::round(v * 100) / 100;
        // Time: between its neighbours and inside the clip, on frames.
        Micros t = tmp.frame_floor(base->key_to_timeline(b0.t) + dt);
        t = std::clamp(t, c->start, std::max(c->start, c->end() - 1));
        Micros kt = c->key_time(t);
        const Micros gap = c->source_span(tmp.frame_time(1));
        if (drag_key_ > 0)
            kt = std::max(kt, k[std::size_t(drag_key_ - 1)].t + gap);
        if (drag_key_ + 1 < int(k.size()))
            kt = std::min(kt, k[std::size_t(drag_key_ + 1)].t - gap);
        k[std::size_t(drag_key_)] = {kt, v};
        tmp.touch();
        ok = true;
        const double db = v > 0 ? 20 * std::log10(v) : -INFINITY;
        if (v > 0)
            std::snprintf(label, sizeof label, "Volume %.0f %% (%+.1f dB) at %s", v * 100, db,
                          format_time(c->key_to_timeline(kt), tmp.fps()).c_str());
        else
            std::snprintf(label, sizeof label, "Silent at %s", format_time(c->key_to_timeline(kt), tmp.fps()).c_str());
        signal_hint.emit(label);
        drag_bubble_ = label;
        break;
    }
    case Drag::FadeIn:
    case Drag::FadeOut: {
        const bool in = drag_ == Drag::FadeIn;
        const Track *t = drag_base_.track_of(drag_clip_);
        const char *type = fade_type(*t);
        const double len = double(base->duration()) / kSecond;
        // Pointer distance from the clip's edge, in seconds, to 0.1 s.
        const double edge_x = in ? x_of(base->start) : x_of(base->end());
        double v = (in ? x - edge_x : edge_x - x) / pps_;
        v = std::clamp(std::round(v * 10) / 10, 0.0, std::min(10.0, len));
        Clip *c = tmp.clip(drag_clip_);
        Effect *f = nullptr;
        for (auto &e : c->effects)
            if (e.type == type)
                f = &e;
        if (!f) {
            Effect e = make_effect(type);
            e.params["in"] = 0;
            e.params["out"] = 0;
            c->effects.push_back(e);
            f = &c->effects.back();
        }
        f->enabled = true;
        // The two fades may not overlap.
        const double other = f->params[in ? "out" : "in"];
        v = std::min(v, std::max(0.0, len - other));
        f->params[in ? "in" : "out"] = v;
        tmp.touch();
        ok = true;
        std::snprintf(label, sizeof label, "%s %.1f s", in ? "Fade in" : "Fade out", v);
        signal_hint.emit(std::string(label) + (v > 0 ? "" : " (no fade)"));
        drag_bubble_ = label;
        break;
    }
    case Drag::Volume: {
        const Track *t = drag_base_.track_of(drag_clip_);
        const Row *r = row_of(t->id);
        const double wh = r->h - 7 - kLabel;
        const double v = std::clamp(base->volume - (y - drag_y0_) / wh * 2.0, 0.0, 2.0);
        tmp.clip(drag_clip_)->volume = std::round(v * 100) / 100;
        ok = true;
        std::snprintf(label, sizeof label, "Clip volume %.0f %%", tmp.clip(drag_clip_)->volume * 100);
        signal_hint.emit(label);
        drag_bubble_ = label;
        break;
    }
    case Drag::MoveMany: {
        // The clicked clip leads; the rest keep their distance to it.
        std::vector<int> excl;
        for (int id : drag_many_) {
            excl.push_back(id);
            if (const Clip *k = drag_base_.clip(id))
                if (k->link)
                    excl.push_back(k->link);
        }
        Micros start = std::max<Micros>(0, base->start + dt);
        bool s1 = false, s2 = false;
        const Micros a = snap(start, excl, &s1);
        const Micros b = snap(start + base->duration(), excl, &s2);
        if (s1 && (!s2 || std::llabs(a - start) <= std::llabs(b - start - base->duration()))) {
            start = a;
            snap_guide_ = a;
        } else if (s2) {
            start = b - base->duration();
            snap_guide_ = b;
        }
        start = tmp.frame_floor(std::max<Micros>(0, start));
        Micros d = start - base->start;
        Micros earliest = base->start;
        for (int id : drag_many_)
            if (const Clip *k = drag_base_.clip(id))
                earliest = std::min(earliest, k->start);
        d = std::max(d, -earliest);
        ok = tmp.move_many(drag_many_, d, with);
        std::snprintf(label, sizeof label, "Move %zu clips by %+.2f s", drag_many_.size(), double(d) / kSecond);
        signal_hint.emit(label);
        drag_bubble_ = label + 5;
        break;
    }
    default:
        break;
    }
    if (snap_guide_ >= 0) {
        snap_label_ = "Snaps to cut " + format_time(snap_guide_, tmp.fps());
        if (snap_guide_ == editor_.playhead())
            snap_label_ = "Snaps to playhead";
        for (const auto &m : tmp.markers)
            if (m.time == snap_guide_)
                snap_label_ = "Snaps to marker \u201c" + m.name + "\u201d";
    }
    if (ok)
        editor_.drag([&](Project &p) {
            p = tmp;
            return true;
        });
    redraw();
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
    if (drag_ == Drag::Box) {
        if (!drag_started_ && std::fabs(e->x - drag_x0_) < 4 && std::abs(int(e->y) - drag_y0_) < 4)
            return true;
        drag_started_ = true;
        box_x1_ = e->x;
        box_y1_ = std::max<double>(kRuler, e->y);
        update_box_selection(e->state);
        redraw();
        return true;
    }
    if (drag_ != Drag::None) {
        if (!drag_started_) {
            if (std::fabs(e->x - drag_x0_) < 3 && std::abs(int(e->y) - drag_y0_) < 3)
                return true;
            drag_started_ = true;
            const char *label = drag_ == Drag::Move      ? "Move clip"
                                : drag_ == Drag::MoveMany ? "Move clips"
                                : drag_ == Drag::Volume  ? "Clip volume"
                                : drag_ == Drag::VolPoint ? "Volume point"
                                : drag_ == Drag::Key     ? "Move keyframe"
                                : drag_ == Drag::FadeIn  ? "Fade in"
                                : drag_ == Drag::FadeOut ? "Fade out"
                                : drag_ == Drag::TrimIn  ? "Trim clip start"
                                : drag_ == Drag::Roll    ? "Roll edit"
                                : drag_ == Drag::Slip    ? "Slip clip"
                                : drag_ == Drag::Slide   ? "Slide clip"
                                                         : "Trim clip end";
            editor_.begin_drag(label);
        }
        apply_drag(e->x, int(e->y), e->state);
        return true;
    }
    int edge = 0;
    int fside = 0;
    const int fid = tool_ == Tool::Select ? fade_handle_at(e->x, int(e->y), &fside) : 0;
    Micros hover_kt = -1;
    const int kid = tool_ == Tool::Select ? key_diamond_at(e->x, int(e->y), &hover_kt) : 0;
    const int id = clip_at(e->x, int(e->y), &edge);
    if (fid)
        edge = 2 * fside;  // a fade handle: its own cursor
    if (kid)
        hover_key_clip_ = kid;
    else
        hover_key_clip_ = 0;
    if (id != hover_clip_ || edge != hover_edge_ || tool_ == Tool::Razor || kid) {
        hover_clip_ = id;
        hover_edge_ = edge;
        if (auto win = canvas_.get_window()) {
            if (tool_ == Tool::Razor)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), "crosshair"));
            else if (tool_ == Tool::Trim && id)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), edge ? "col-resize" : "ew-resize"));
            else if (edge == 2 || edge == -2)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), "col-resize"));
            else if (kid)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), "ew-resize"));
            else if (edge)
                win->set_cursor(Gdk::Cursor::create(canvas_.get_display(), edge < 0 ? "w-resize" : "e-resize"));
            else
                win->set_cursor();
        }
        redraw();
    }
    return true;
}

void TimelineView::update_box_selection(guint state) {
    (void)state;
    const double xa = std::min(box_x0_, box_x1_), xb = std::max(box_x0_, box_x1_);
    const double ya = std::min(box_y0_, box_y1_), yb = std::max(box_y0_, box_y1_);
    std::vector<int> ids = box_before_;
    const Project &p = editor_.project;
    for (const auto &r : rows_) {
        if (r.y + r.h - 5 < ya || r.y + 2 > yb)
            continue;
        const Track *t = p.track(r.track);
        if (!t)
            continue;
        for (const auto &c : t->clips)
            if (x_of(c.start) < xb && x_of(c.end()) > xa)
                ids.push_back(c.id);
    }
    editor_.select_set(ids);
    char buf[64];
    std::snprintf(buf, sizeof buf, editor_.selection().size() == 1 ? "%zu clip selected" : "%zu clips selected",
                  editor_.selection().size());
    signal_hint.emit(buf);
}

bool TimelineView::on_release(GdkEventButton *) {
    if (drag_ == Drag::Box) {
        drag_ = Drag::None;
        drag_started_ = false;
        redraw();
        return true;
    }
    const bool moved = drag_ == Drag::Move && drag_started_;
    if (drag_ == Drag::Roll || drag_ == Drag::Slip || drag_ == Drag::Slide)
        signal_trim_view_end.emit();
    if (drag_ != Drag::None && drag_ != Drag::Scrub && drag_started_)
        editor_.end_drag();
    if (moved && theme::animations()) {
        settle_clip_ = drag_clip_;
        settle_t0_ = g_get_monotonic_time();
        if (!settle_tick_)
            settle_tick_ = canvas_.add_tick_callback([this](const Glib::RefPtr<Gdk::FrameClock> &) {
                redraw();
                if (g_get_monotonic_time() - settle_t0_ > 200000) {
                    settle_clip_ = 0;
                    settle_tick_ = 0;
                    return false;
                }
                return true;
            });
    }
    drag_ = Drag::None;
    drag_started_ = false;
    drag_orig_start_ = -1;
    drag_bubble_.clear();
    snap_guide_ = -1;
    snap_from_drag_ = false;
    // The pointer gesture is over, also after Esc cancelled it.
    editor_.end_drag();
    redraw();
    return true;
}

bool TimelineView::cancel_drag() {
    if (drag_ == Drag::Box) {
        // Esc during a drag box: back to the selection before it.
        drag_ = Drag::None;
        drag_started_ = false;
        editor_.select_set(box_before_);
        redraw();
        return true;
    }
    if ((drag_ != Drag::Move && drag_ != Drag::MoveMany && drag_ != Drag::TrimIn && drag_ != Drag::TrimOut &&
         drag_ != Drag::Volume && drag_ != Drag::FadeIn && drag_ != Drag::FadeOut && drag_ != Drag::VolPoint &&
         drag_ != Drag::Key && drag_ != Drag::Roll && drag_ != Drag::Slip && drag_ != Drag::Slide) ||
        !drag_started_)
        return false;
    drag_ = Drag::None;
    drag_started_ = false;
    drag_orig_start_ = -1;
    drag_bubble_.clear();
    snap_guide_ = -1;
    snap_label_.clear();
    snap_from_drag_ = false;
    redraw();
    return true;
}

bool TimelineView::on_leave(GdkEventCrossing *) {
    if (hover_clip_) {
        hover_clip_ = 0;
        hover_edge_ = 0;
        redraw();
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
    redraw();
    return false;
}

int TimelineView::cut_clip_near(double x, int y) const {
    // The clip whose start (a cut with a clip just before it) is nearest to
    // x, on the row under y if it has one, else on any picture track.
    const Project &p = editor_.project;
    const Row *r = row_at(y);
    int best = 0;
    double best_d = 30;
    for (const auto &t : p.tracks) {
        if (r && t.id != r->track && t.kind != TrackKind::Video)
            continue;
        for (const auto &c : t.clips) {
            if (!p.previous_adjacent(c.id))
                continue;
            const double d = std::fabs(x_of(c.start) - x) - (r && t.id == r->track ? 4 : 0);
            if (d < best_d) {
                best_d = d;
                best = c.id;
            }
        }
    }
    return best;
}

int TimelineView::marker_flag_at(double x, double y) const {
    if (y < 2 || y > 18)
        return -1;
    for (std::size_t i = marker_flags_.size(); i-- > 0;)
        if (x >= marker_flags_[i].first && x <= marker_flags_[i].first + marker_flags_[i].second)
            return int(i);
    return -1;
}

void TimelineView::rename_marker(std::size_t index, double x) {
    if (index >= editor_.project.markers.size())
        return;
    marker_index_ = int(index);
    marker_entry_.set_text(editor_.project.markers[index].name);
    Gdk::Rectangle rect(int(x), 2, 1, 16);
    marker_pop_.set_pointing_to(rect);
    marker_pop_.popup();
    marker_entry_.grab_focus();
}

void TimelineView::on_drop(const Glib::RefPtr<Gdk::DragContext> &ctx, int x, int y, const Gtk::SelectionData &data,
                           guint info, guint time) {
    std::vector<std::string> paths;
    std::string item;
    if (info == 1) {
        const std::string p = data.get_data_as_string();
        if (p.rfind("title:", 0) == 0 || p.rfind("transition:", 0) == 0)
            item = p;
        else if (!p.empty())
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
    redraw();
    ctx->drag_finish(!paths.empty() || !item.empty(), false, time);
    if (!item.empty()) {
        const int cut = item.rfind("transition:", 0) == 0 ? cut_clip_near(x, y) : 0;
        signal_item_drop.emit(item, t, r ? r->track : 0, cut);
    } else if (!paths.empty()) {
        signal_drop.emit(paths, t, r ? r->track : 0);
    }
}

// ---------------------------------------------------------------- FW7 trims

void TimelineView::emit_trim_view(const Project &p, Drag mode, int id) {
    const Clip *c = p.clip(id);
    if (!c)
        return;
    const Micros f = p.frame_time(1);
    const double fps = p.fps();
    if (mode == Drag::Roll) {
        const Clip *n = p.next_adjacent(id);
        const Micros cut = c->end();
        signal_trim_view.emit(std::max<Micros>(0, cut - f), cut, "OUT  " + c->name + "  " + format_time(cut, fps),
                              "IN  " + (n ? n->name : std::string()) + "  " + format_time(cut, fps));
    } else if (mode == Drag::Slip) {
        signal_trim_view.emit(c->start, std::max(c->start, c->end() - f),
                              "FIRST  " + format_timecode(c->in, fps), "LAST  " + format_timecode(c->source_time(c->end() - f), fps));
    } else {
        const Clip *a = p.previous_adjacent(id);
        const Clip *b = p.next_adjacent(id);
        signal_trim_view.emit(std::max<Micros>(0, c->start - f), c->end(),
                              "BEFORE  " + (a ? a->name : std::string("gap")) + "  " + format_time(c->start, fps),
                              "AFTER  " + (b ? b->name : std::string("gap")) + "  " + format_time(c->end(), fps));
    }
}

std::string TimelineView::trim_target_name() const {
    const Project &p = editor_.project;
    if (trim_mode_ != Drag::None && p.clip(trim_clip_)) {
        const char *m = trim_mode_ == Drag::Roll ? "Roll the cut after" : trim_mode_ == Drag::Slip ? "Slip" : "Slide";
        return std::string(m) + " \u201c" + p.clip(trim_clip_)->name + "\u201d";
    }
    if (const Clip *c = p.clip(editor_.selected()))
        return "Slip \u201c" + c->name + "\u201d";
    return "";
}

bool TimelineView::trim_by_frames(int frames, std::string *what) {
    Drag mode = trim_mode_;
    int id = trim_clip_;
    if (mode == Drag::None || !editor_.project.clip(id)) {
        mode = Drag::Slip;
        id = editor_.selected();
    }
    if (!editor_.project.clip(id) || frames == 0) {
        if (what)
            *what = "Select a clip, or drag a cut or clip with the Trim tool first";
        return false;
    }
    const Micros delta = editor_.project.frame_time(std::abs(frames)) * (frames < 0 ? -1 : 1);
    const char *label = mode == Drag::Roll ? "Roll edit" : mode == Drag::Slip ? "Slip clip" : "Slide clip";
    const bool ok = editor_.edit(label, [&](Project &p) {
        if (mode == Drag::Roll)
            return p.roll(id, delta, linked);
        if (mode == Drag::Slip)
            return p.slip(id, p.clip(id)->source_span(delta), linked);
        return p.slide(id, delta, linked);
    });
    if (what) {
        char b[96];
        std::snprintf(b, sizeof b, "%s %+d frames%s", label, frames, ok ? "" : ": not enough media or room");
        *what = b;
    }
    return ok;
}

MinimapMap TimelineView::minimap_map() const {
    MinimapMap m;
    m.duration = std::max<Micros>(editor_.project.duration(), kSecond);
    m.width = std::max(1, minimap_.get_allocated_width());
    m.scroll = hadj_ ? hadj_->get_value() : 0;
    m.pps = pps_;
    m.canvas_w = std::max(1, canvas_.get_allocated_width());
    return m;
}

void TimelineView::minimap_pan_to(double x) {
    MinimapMap m = minimap_map();
    double vx = 0, vw = 0;
    m.viewport(vx, vw);
    hadj_->set_value(m.scroll_for_viewport_x(x - vw / 2));
    redraw();
    minimap_.queue_draw();
}

void TimelineView::minimap_zoom_to(double left, double right) {
    MinimapMap m = minimap_map();
    double pps = pps_, scroll = 0;
    m.zoom_viewport(left, right, pps, scroll);
    pps_ = pps;
    update_scroll();
    hadj_->set_value(scroll);
    redraw();
    signal_zoom_changed.emit(pps_);
    minimap_.queue_draw();
}

bool TimelineView::on_minimap_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int w = minimap_.get_allocated_width();
    const int h = minimap_.get_allocated_height();
    const Project &p = editor_.project;
    MinimapMap map = minimap_map();
    map.width = w;
    const bool rebuild = !mini_layer_ || mini_rev_ != p.revision() || mini_w_ != w || mini_h_ != h;
    if (rebuild && w > 0 && h > 0) {
        if (auto win = minimap_.get_window())
            mini_layer_ = win->create_similar_image_surface(Cairo::FORMAT_ARGB32, w, h, 0);
        if (mini_layer_) {
            auto mc = Cairo::Context::create(mini_layer_);
            mc->set_source_rgb(0.08, 0.09, 0.11);
            mc->rectangle(0, 0, w, h);
            mc->fill();
            int row = 0;
            const int rows = std::max(1, int(p.tracks.size()));
            const double rh = std::max(2.0, double(h - 4) / rows);
            for (const Track &t : p.tracks) {
                const double y = 2 + row * rh;
                for (const Clip &c : t.clips) {
                    const double x0 = map.x_of(c.start);
                    const double x1 = map.x_of(c.end());
                    if (t.kind == TrackKind::Audio)
                        mc->set_source_rgb(0.28, 0.55, 0.42);
                    else if (t.kind == TrackKind::Overlay)
                        mc->set_source_rgb(0.72, 0.62, 0.28);
                    else
                        mc->set_source_rgb(0.32, 0.48, 0.72);
                    mc->rectangle(x0, y, std::max(1.0, x1 - x0), std::max(1.5, rh - 1));
                    mc->fill();
                }
                ++row;
            }
            mini_rev_ = p.revision();
            mini_w_ = w;
            mini_h_ = h;
        }
    }
    if (mini_layer_) {
        cr->set_source(mini_layer_, 0, 0);
        cr->paint();
    } else {
        cr->set_source_rgb(0.08, 0.09, 0.11);
        cr->rectangle(0, 0, w, h);
        cr->fill();
    }
    double vx = 0, vw = 0;
    map.viewport(vx, vw);
    cr->set_source_rgba(0.30, 0.85, 0.45, 0.18);
    cr->rectangle(vx, 0, vw, h);
    cr->fill();
    cr->set_source_rgba(0.30, 0.85, 0.45, 0.9);
    cr->set_line_width(1.5);
    cr->rectangle(vx + 0.5, 0.5, std::max(2.0, vw - 1), h - 1);
    cr->stroke();
    const double px = map.x_of(editor_.playhead());
    cr->set_source_rgb(0.95, 0.35, 0.32);
    cr->set_line_width(1);
    cr->move_to(px + 0.5, 0);
    cr->line_to(px + 0.5, h);
    cr->stroke();
    return true;
}

bool TimelineView::on_minimap_press(GdkEventButton *e) {
    if (e->button != 1)
        return false;
    MinimapMap map = minimap_map();
    double vx = 0, vw = 0;
    map.viewport(vx, vw);
    mini_x0_ = e->x;
    if (std::fabs(e->x - vx) <= 5)
        mini_drag_ = MiniDrag::Left;
    else if (std::fabs(e->x - (vx + vw)) <= 5)
        mini_drag_ = MiniDrag::Right;
    else {
        mini_drag_ = MiniDrag::Pan;
        minimap_pan_to(e->x);
    }
    return true;
}

bool TimelineView::on_minimap_motion(GdkEventMotion *e) {
    if (mini_drag_ == MiniDrag::None)
        return false;
    MinimapMap map = minimap_map();
    double vx = 0, vw = 0;
    map.viewport(vx, vw);
    if (mini_drag_ == MiniDrag::Pan)
        minimap_pan_to(e->x);
    else if (mini_drag_ == MiniDrag::Left)
        minimap_zoom_to(e->x, vx + vw);
    else if (mini_drag_ == MiniDrag::Right)
        minimap_zoom_to(vx, e->x);
    return true;
}

bool TimelineView::on_minimap_release(GdkEventButton *) {
    mini_drag_ = MiniDrag::None;
    return true;
}
