// SPDX-License-Identifier: GPL-3.0-or-later
#include "preview_panel.hpp"

#include "../engine/compositor.hpp"
#include "../engine/media.hpp"
#include "../engine/overlay_render.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>

using namespace lve;
using Clock = std::chrono::steady_clock;

namespace {
double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
}  // namespace

PreviewPanel::PreviewPanel(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0), editor_(editor) {
    get_style_context()->add_class("lve-preview");
    engine_ = std::make_unique<PreviewEngine>(editor_.project, editor_.mutex);
    engine_->set_proxy_lookup([this](const std::string &path) { return editor_.analyzer.proxy_for(path); });
    engine_->set_notify([this] { frame_ready_.emit(); });
    frame_ready_.connect(sigc::mem_fun(*this, &PreviewPanel::on_frame));
    area_.on_drawn = [this] { on_drawn(); };
    area_.set_size_request(320, 180);

    handles_.add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
    handles_.signal_draw().connect(sigc::mem_fun(*this, &PreviewPanel::on_overlay_draw));
    handles_.signal_button_press_event().connect(sigc::mem_fun(*this, &PreviewPanel::on_press));
    handles_.signal_motion_notify_event().connect(sigc::mem_fun(*this, &PreviewPanel::on_motion));
    handles_.signal_button_release_event().connect(sigc::mem_fun(*this, &PreviewPanel::on_release));
    overlay_.add(area_);
    overlay_.add_overlay(handles_);
    picture_row_.pack_start(overlay_, Gtk::PACK_EXPAND_WIDGET);
    meters_.set_size_request(18, -1);
    meters_.set_tooltip_text("Output level (dBFS)");
    meters_.signal_draw().connect(sigc::mem_fun(*this, &PreviewPanel::on_meter_draw));
    picture_row_.pack_start(meters_, Gtk::PACK_SHRINK);
    pack_start(picture_row_, Gtk::PACK_EXPAND_WIDGET);

    bar_.set_border_width(4);
    bar_.get_style_context()->add_class("lve-transport");
    time_.set_width_chars(22);
    time_.set_xalign(0);
    bar_.pack_start(time_, Gtk::PACK_SHRINK);
    auto *mid = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 2));
    start_ = icon_button("media-skip-backward", "|\u25c0", "Go to start (Home)");
    back_ = icon_button("media-seek-backward", "\u25c0|", "Previous frame (Left)");
    play_ = icon_button("media-playback-start", "\u25b6", "Play / pause (Space)");
    fwd_ = icon_button("media-seek-forward", "|\u25b6", "Next frame (Right)");
    end_ = icon_button("media-skip-forward", "\u25b6|", "Go to end (End)");
    play_->get_style_context()->add_class("lve-play");
    for (auto *b : {start_, back_, play_, fwd_, end_})
        mid->pack_start(*b, Gtk::PACK_SHRINK);
    start_->signal_clicked().connect([this] { seek(0); });
    end_->signal_clicked().connect([this] { seek(editor_.project.duration()); });
    back_->signal_clicked().connect([this] { step(-1); });
    fwd_->signal_clicked().connect([this] { step(1); });
    play_->signal_clicked().connect([this] { toggle_play(); });
    bar_.set_center_widget(*mid);
    speed_.get_style_context()->add_class("dim-label");
    mid->pack_start(speed_, Gtk::PACK_SHRINK);

    full_ = icon_button("view-fullscreen", "\u26f6", "Fullscreen preview (F11)");
    full_->signal_clicked().connect([this] { signal_fullscreen.emit(); });
    bar_.pack_end(*full_, Gtk::PACK_SHRINK);
    quality_.append("full", "Full");
    quality_.append("half", "Half");
    quality_.append("quarter", "Quarter");
    quality_.set_tooltip_text("Preview quality. Half and Quarter use proxies when they are ready. Export is always full quality.");
    quality_.set_active_id("half");
    quality_.signal_changed().connect([this] {
        const std::string q = quality_.get_active_id();
        engine_->set_quality(q == "full" ? 1.0 : q == "quarter" ? 0.25 : 0.5);
    });
    bar_.pack_end(quality_, Gtk::PACK_SHRINK);
    volume_.set_range(0, 100);
    volume_.set_value(100);
    volume_.set_draw_value(false);
    volume_.set_size_request(80, -1);
    volume_.set_tooltip_text("Monitor volume (not saved, not exported)");
    volume_.signal_value_changed().connect([this] { engine_->set_monitor_volume(volume_.get_value() / 100.0); });
    bar_.pack_end(volume_, Gtk::PACK_SHRINK);
    auto *vol_icon = Gtk::manage(new Gtk::Image());
    vol_icon->set_from_icon_name("audio-volume-high", Gtk::ICON_SIZE_SMALL_TOOLBAR);
    bar_.pack_end(*vol_icon, Gtk::PACK_SHRINK);
    pack_start(bar_, Gtk::PACK_SHRINK);

    engine_->set_quality(0.5);
    editor_.signal_changed.connect([this] {
        edit_time_ = Clock::now();
        edit_pending_ = true;
        engine_->refresh();
        handles_.queue_draw();
        update_time();
    });
    editor_.signal_selection.connect([this] { handles_.queue_draw(); });
    editor_.signal_media.connect([this] { engine_->media_changed(); });
    editor_.signal_playhead.connect([this](bool from_preview) {
        if (!from_preview)
            seek(editor_.playhead());
    });
    tick_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &PreviewPanel::tick), 33);
    update_time();
    engine_->seek(0);
}

PreviewPanel::~PreviewPanel() {
    tick_.disconnect();
    engine_->set_notify(nullptr);
    engine_.reset();
}

void PreviewPanel::toggle_play() {
    if (engine_->playing())
        pause();
    else
        play(1.0);
}

void PreviewPanel::play(double speed) {
    if (speed > 0 && editor_.playhead() >= editor_.project.duration() - editor_.project.frame_time(1))
        seek(0);
    engine_->play(speed);
    update_play_button();
}

void PreviewPanel::pause() {
    engine_->pause();
    update_play_button();
    editor_.set_playhead(engine_->position(), true);
}

void PreviewPanel::shuttle(int dir) {
    if (dir == 0) {
        pause();
        return;
    }
    double s = engine_->playing() ? engine_->speed() : 0;
    if (dir > 0)
        s = s <= 0 ? 1 : std::min(4.0, s * 2);
    else
        s = s >= 0 ? -1 : std::max(-4.0, s * 2);
    play(s);
}

void PreviewPanel::step(int frames) {
    if (engine_->playing())
        pause();
    const Project &p = editor_.project;
    const std::int64_t f = std::max<std::int64_t>(0, p.frame_at(editor_.playhead() + p.frame_time(1) / 2) + frames);
    editor_.set_playhead(std::min(p.frame_time(f), p.duration()));
}

void PreviewPanel::seek(Micros t) {
    t = std::clamp<Micros>(t, 0, std::max<Micros>(0, editor_.project.duration()));
    seek_time_ = Clock::now();
    shown_seek_ = engine_->seek(t);
    if (editor_.playhead() != t)
        editor_.set_playhead(t, true);
    update_time();
}

void PreviewPanel::set_quality(const std::string &id) { quality_.set_active_id(id); }

void PreviewPanel::set_compare(bool on) {
    compare_ = on;
    engine_->set_compare(on);
    handles_.queue_draw();
}

void PreviewPanel::set_safe_area(bool on) {
    safe_area_ = on;
    handles_.queue_draw();
}

void PreviewPanel::on_frame() {
    PreviewFrame f = engine_->take();
    if (!f.frame)
        return;
    if (engine_->playing())
        editor_.set_playhead(f.time, true);
    area_.show_frame(std::move(f.frame));
    if (f.seek_id && f.seek_id == shown_seek_)
        shown_seek_ = ~0ull;  // mark: shown at the next draw
}

void PreviewPanel::on_drawn() {
    if (shown_seek_ == ~0ull) {
        last_seek_ms_ = ms_since(seek_time_);
        shown_seek_ = 0;
        if (on_seek_shown)
            on_seek_shown();
    }
    if (edit_pending_) {
        last_edit_ms_ = ms_since(edit_time_);
        edit_pending_ = false;
        if (on_edit_shown)
            on_edit_shown();
    }
}

void PreviewPanel::update_time() {
    const Project &p = editor_.project;
    const double fps = p.fps();
    time_.set_markup("<tt><b>" + format_timecode(editor_.playhead(), fps) + "</b> / " +
                     format_timecode(p.duration(), fps) + "</tt>");
}

void PreviewPanel::update_play_button() {
    const bool on = engine_->playing();
    set_button_icon(*play_, on ? "media-playback-pause" : "media-playback-start", on ? "\u275a\u275a" : "\u25b6");
    const double s = engine_->speed();
    if (on && s != 1.0)
        speed_.set_text((s > 0 ? "\u25b6 " : "\u25c0 ") + std::to_string(int(std::fabs(s))) + "\u00d7");
    else
        speed_.set_text("");
}

bool PreviewPanel::tick() {
    if (engine_->take_ended()) {
        update_play_button();
        editor_.set_playhead(engine_->position(), true);
    }
    if (engine_->playing())
        update_time();
    // Meters fall back slowly.
    for (int ch = 0; ch < 2; ++ch) {
        const float v = engine_->playing() ? engine_->meter(ch) : 0.f;
        peak_hold_[ch] = std::max(v, peak_hold_[ch] * 0.85f);
    }
    meters_.queue_draw();
    return true;
}

bool PreviewPanel::on_meter_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int w = meters_.get_allocated_width(), h = meters_.get_allocated_height();
    cr->set_source_rgb(0.08, 0.09, 0.11);
    cr->paint();
    const double bw = (w - 6) / 2.0;
    for (int ch = 0; ch < 2; ++ch) {
        const double x = 2 + ch * (bw + 2);
        const float v = peak_hold_[ch];
        const double db = v > 1e-6f ? 20 * std::log10(v) : -90;
        const double frac = std::clamp((db + 60) / 60, 0.0, 1.0);
        const double top = 4 + (h - 8) * (1 - frac);
        // Green to -12, yellow to -3, red above.
        auto y_of = [&](double d) { return 4 + (h - 8) * (1 - (d + 60) / 60); };
        cr->set_source_rgb(0.18, 0.2, 0.23);
        cr->rectangle(x, 4, bw, h - 8);
        cr->fill();
        struct Zone {
            double lo, hi, r, g, b;
        } zones[] = {{-60, -12, 0.30, 0.69, 0.31}, {-12, -3, 0.95, 0.77, 0.2}, {-3, 0, 0.9, 0.25, 0.2}};
        for (auto &z : zones) {
            const double y0 = std::max(top, y_of(z.hi)), y1 = y_of(z.lo);
            if (y1 > y0) {
                cr->set_source_rgb(z.r, z.g, z.b);
                cr->rectangle(x, y0, bw, y1 - y0);
                cr->fill();
            }
        }
    }
    return true;
}

bool PreviewPanel::picture_rect(double &x, double &y, double &w, double &h) const {
    const Project &p = editor_.project;
    const double aw = handles_.get_allocated_width(), ah = handles_.get_allocated_height();
    if (aw < 4 || ah < 4 || p.width <= 0 || p.height <= 0)
        return false;
    const double aspect = double(p.width) / p.height;
    if (aw / ah > aspect) {
        h = ah;
        w = ah * aspect;
    } else {
        w = aw;
        h = aw / aspect;
    }
    x = (aw - w) / 2;
    y = (ah - h) / 2;
    return true;
}

bool PreviewPanel::clip_box(const Clip &c, Box &out) {
    const Project &p = editor_.project;
    if (c.kind == ClipKind::Text) {
        int w = 0, h = 0;
        text_size(c.text, c.xf.scale, w, h);
        out = {c.xf.x, c.xf.y, double(w), double(h)};
        return w > 0;
    }
    int sw = 0, sh = 0;
    bool media = c.kind == ClipKind::Media;
    if (media) {
        const MediaItem *m = p.media_item(c.path);
        if (!m || !m->width)
            return false;
        sw = m->width;
        sh = m->height;
    } else {
        auto it = image_sizes_.find(c.path);
        if (it == image_sizes_.end()) {
            int iw = 0, ih = 0;
            image_size(c.path, iw, ih);
            it = image_sizes_.emplace(c.path, std::make_pair(iw, ih)).first;
        }
        sw = it->second.first;
        sh = it->second.second;
        if (!sw)
            return false;
    }
    const Placement pl = place_picture(p, c, sw, sh, AVRational{1, 1}, 1.0, media);
    out = {double(pl.x), double(pl.y), double(pl.w), double(pl.h)};
    return true;
}

int PreviewPanel::hit(double wx, double wy, int *corner) {
    double rx, ry, rw, rh;
    *corner = -1;
    if (!picture_rect(rx, ry, rw, rh))
        return 0;
    const Project &p = editor_.project;
    const double s = rw / p.width;
    const double px = (wx - rx) / s, py = (wy - ry) / s;
    const double grab = 8 / s;
    // The selected clip's corners first.
    if (const Clip *sel = p.clip(editor_.selected())) {
        Box b;
        if (!sel->fit || sel->kind == ClipKind::Text)
            if (sel->covers(editor_.playhead()) && clip_box(*sel, b)) {
                const double cx[4] = {b.x, b.x + b.w, b.x, b.x + b.w}, cy[4] = {b.y, b.y, b.y + b.h, b.y + b.h};
                for (int i = 0; i < 4; ++i)
                    if (std::fabs(px - cx[i]) < grab && std::fabs(py - cy[i]) < grab) {
                        *corner = i;
                        return sel->id;
                    }
            }
    }
    auto layers = p.layers_at(editor_.playhead());
    for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
        if (it->outgoing)
            continue;
        Box b;
        if (!clip_box(*it->clip, b))
            continue;
        if (px >= b.x && px < b.x + b.w && py >= b.y && py < b.y + b.h)
            return it->clip->id;
    }
    return 0;
}

bool PreviewPanel::on_overlay_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    double rx, ry, rw, rh;
    if (!picture_rect(rx, ry, rw, rh))
        return false;
    const Project &p = editor_.project;
    const double s = rw / p.width;
    if (compare_) {
        cr->set_source_rgba(1, 1, 1, 0.8);
        cr->set_line_width(1);
        cr->move_to(rx + rw / 2 + 0.5, ry);
        cr->line_to(rx + rw / 2 + 0.5, ry + rh);
        cr->stroke();
        cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_BOLD);
        cr->set_font_size(11);
        cr->move_to(rx + 8, ry + 16);
        cr->show_text("Before");
        cr->move_to(rx + rw / 2 + 8, ry + 16);
        cr->show_text("After");
    }
    const Clip *c = p.clip(editor_.selected());
    if (!c || !c->covers(editor_.playhead()) || p.track_of(c->id)->kind == TrackKind::Audio)
        return false;
    const bool movable = !c->fit || c->kind == ClipKind::Text;
    if (safe_area_ && (dragging_ || c->kind == ClipKind::Text)) {
        // Title-safe (90%) guide.
        std::vector<double> dash = {4, 4};
        cr->set_dash(dash, 0);
        cr->set_source_rgba(1, 1, 1, 0.25);
        cr->set_line_width(1);
        cr->rectangle(rx + rw * 0.05 + 0.5, ry + rh * 0.05 + 0.5, rw * 0.9, rh * 0.9);
        cr->stroke();
        cr->unset_dash();
    }
    Box b;
    if (!clip_box(*c, b))
        return false;
    const double x = rx + b.x * s, y = ry + b.y * s, w = b.w * s, h = b.h * s;
    cr->set_source_rgba(0.30, 0.69, 0.31, 0.95);
    cr->set_line_width(1.5);
    if (!movable) {
        std::vector<double> dash = {6, 4};
        cr->set_dash(dash, 0);
    }
    cr->rectangle(x + 0.5, y + 0.5, w, h);
    cr->stroke();
    cr->unset_dash();
    if (movable)
        for (int i = 0; i < 4; ++i) {
            const double cx = i & 1 ? x + w : x, cy = i & 2 ? y + h : y;
            cr->rectangle(cx - 4, cy - 4, 8, 8);
            cr->set_source_rgb(1, 1, 1);
            cr->fill_preserve();
            cr->set_source_rgb(0.30, 0.69, 0.31);
            cr->stroke();
        }
    return false;
}

bool PreviewPanel::on_press(GdkEventButton *e) {
    if (e->button != 1)
        return false;
    handles_.grab_focus();
    int corner = -1;
    const int id = hit(e->x, e->y, &corner);
    if (e->type == GDK_2BUTTON_PRESS) {
        const Clip *c = editor_.project.clip(id);
        if (c && c->kind == ClipKind::Text)
            signal_edit_text.emit();
        return true;
    }
    if (e->type != GDK_BUTTON_PRESS)
        return true;
    editor_.select(id);
    const Clip *c = editor_.project.clip(id);
    if (!c || !editor_.project.editable(id) || (c->fit && c->kind != ClipKind::Text))
        return true;
    if (!clip_box(*c, drag_box_))
        return true;
    drag_clip_ = id;
    drag_corner_ = corner;
    press_x_ = e->x;
    press_y_ = e->y;
    drag_base_ = c->xf;
    dragging_ = true;
    editor_.begin_drag(corner < 0 ? "Move on preview" : "Resize on preview");
    return true;
}

bool PreviewPanel::on_motion(GdkEventMotion *e) {
    double rx, ry, rw, rh;
    if (!picture_rect(rx, ry, rw, rh))
        return false;
    if (!dragging_) {
        int corner = -1;
        const int id = hit(e->x, e->y, &corner);
        const char *cursor = nullptr;
        if (corner == 0 || corner == 3)
            cursor = "nwse-resize";
        else if (corner == 1 || corner == 2)
            cursor = "nesw-resize";
        else if (id) {
            const Clip *c = editor_.project.clip(id);
            if (c && (!c->fit || c->kind == ClipKind::Text))
                cursor = "move";
        }
        auto win = handles_.get_window();
        if (win)
            win->set_cursor(cursor ? Gdk::Cursor::create(get_display(), cursor) : Glib::RefPtr<Gdk::Cursor>());
        return false;
    }
    const Project &p = editor_.project;
    const double s = rw / p.width;
    double dx = (e->x - press_x_) / s, dy = (e->y - press_y_) / s;
    const Transform base = drag_base_;
    const Box b = drag_box_;
    const int corner = drag_corner_;
    const bool snap = !(e->state & GDK_SHIFT_MASK);
    const int pw = p.width, ph = p.height;
    editor_.drag([=](Project &pr) {
        Clip *c = pr.clip(drag_clip_);
        if (!c)
            return false;
        if (corner < 0) {
            double nx = base.x + dx, ny = base.y + dy;
            if (snap) {
                // Snap edges and centre to the frame's edges, centre and the safe area.
                const double tol = 10 / s;
                auto snap_axis = [&](double pos, double size, double total) {
                    const double targets[] = {0, total * 0.05, total / 2 - size / 2, total * 0.95 - size, total - size};
                    for (double t : targets)
                        if (std::fabs(pos - t) < tol)
                            return t;
                    return pos;
                };
                nx = snap_axis(nx, b.w, pw);
                ny = snap_axis(ny, b.h, ph);
            }
            c->xf.x = std::round(nx);
            c->xf.y = std::round(ny);
        } else {
            // Scale about the opposite corner, keeping the aspect.
            const double ox = corner & 1 ? b.x : b.x + b.w, oy = corner & 2 ? b.y : b.y + b.h;
            const double sx = corner & 1 ? (b.w + dx) / b.w : (b.w - dx) / b.w;
            const double sy = corner & 2 ? (b.h + dy) / b.h : (b.h - dy) / b.h;
            const double f = std::clamp(std::max(sx, sy), 0.05, 20.0);
            c->xf.scale = std::clamp(base.scale * f, 0.01, 8.0);
            const double nw = b.w * f, nh = b.h * f;
            c->xf.x = std::round(corner & 1 ? ox : ox - nw);
            c->xf.y = std::round(corner & 2 ? oy : oy - nh);
        }
        return true;
    });
    return true;
}

bool PreviewPanel::on_release(GdkEventButton *) {
    if (dragging_) {
        dragging_ = false;
        editor_.end_drag();
        handles_.queue_draw();
    }
    return true;
}
