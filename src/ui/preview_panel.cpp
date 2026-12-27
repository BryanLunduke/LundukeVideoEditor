// SPDX-License-Identifier: GPL-3.0-or-later
#include "preview_panel.hpp"

#include "../engine/history.hpp"
#include "render_util.hpp"

#include "../engine/scopes.hpp"

#include "../engine/compositor.hpp"
#include "../engine/effects.hpp"
#include "../engine/grade.hpp"
#include "../engine/media.hpp"
#include "../engine/overlay_render.hpp"

extern "C" {
#include <libswscale/swscale.h>
}
#include "glyphs.hpp"
#include "theme.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace lve;
using Clock = std::chrono::steady_clock;

namespace {
double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

bool scale_rgba(SwsContext *&sws, int &cw, int &ch, int &cf, const AVFrame *src, AVFrame *dst) {
    if (!sws || cw != src->width || ch != src->height || cf != src->format) {
        if (sws)
            sws_freeContext(sws);
        sws = sws_getContext(src->width, src->height, AVPixelFormat(src->format), dst->width, dst->height, AV_PIX_FMT_RGBA,
                             SWS_BILINEAR, nullptr, nullptr, nullptr);
        cw = src->width;
        ch = src->height;
        cf = src->format;
    }
    if (!sws)
        return false;
    sws_scale(sws, src->data, src->linesize, 0, src->height, dst->data, dst->linesize);
    return true;
}
}  // namespace

PreviewPanel::PreviewPanel(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0), editor_(editor) {
    get_style_context()->add_class("lve-preview");
    engine_ = std::make_unique<PreviewEngine>(editor_.project, editor_.mutex);
    engine_->set_proxy_lookup([this](const std::string &path) { return editor_.analyzer.proxy_for(path); });
    engine_->set_conform_proxy_lookup([this](const std::string &path, const lve::ConformPlan &plan) {
        return editor_.analyzer.conform_proxy_for(path, plan);
    });
    engine_->set_notify([this] { frame_ready_.emit(); });
    frame_ready_.connect(sigc::mem_fun(*this, &PreviewPanel::on_frame));
    two_up_dispatch_.connect(sigc::mem_fun(*this, &PreviewPanel::two_up_ready));
    area_.on_drawn = [this] { on_drawn(); };
    area_.set_size_request(160, 72);
    area_.set_hexpand(true);
    area_.set_vexpand(true);
    area_.set_halign(Gtk::ALIGN_FILL);
    area_.set_valign(Gtk::ALIGN_FILL);

    handles_.add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
    handles_.signal_draw().connect(sigc::mem_fun(*this, &PreviewPanel::on_overlay_draw));
    handles_.signal_button_press_event().connect(sigc::mem_fun(*this, &PreviewPanel::on_press));
    handles_.signal_motion_notify_event().connect(sigc::mem_fun(*this, &PreviewPanel::on_motion));
    handles_.signal_button_release_event().connect(sigc::mem_fun(*this, &PreviewPanel::on_release));
    handles_.set_can_focus(true);
    handles_.add_events(Gdk::KEY_PRESS_MASK);
    handles_.set_hexpand(true);
    handles_.set_vexpand(true);
    overlay_.set_hexpand(true);
    overlay_.set_vexpand(true);
    overlay_.add(area_);
    overlay_.add_overlay(handles_);
    // A dark rounded monitor: the picture sits inset in the panel.
    overlay_.set_margin_start(14);
    overlay_.set_margin_top(12);
    overlay_.set_margin_bottom(12);
    picture_row_.pack_start(overlay_, Gtk::PACK_EXPAND_WIDGET);
    meters_.set_size_request(22, -1);
    meters_.set_tooltip_text("Output level (dBFS)");
    meters_.signal_draw().connect(sigc::mem_fun(*this, &PreviewPanel::on_meter_draw));
    picture_row_.pack_start(meters_, Gtk::PACK_SHRINK);
    pack_start(picture_row_, Gtk::PACK_EXPAND_WIDGET);

    // Start screen for an empty project.
    start_screen_.set_halign(Gtk::ALIGN_CENTER);
    start_screen_.set_valign(Gtk::ALIGN_CENTER);
    start_mark_ = Gtk::manage(new Gtk::DrawingArea());
    start_mark_->set_size_request(56, 56);
    start_mark_->set_halign(Gtk::ALIGN_CENTER);
    start_mark_->signal_draw().connect([](const Cairo::RefPtr<Cairo::Context> &cr) {
        theme::draw_mark(cr, 0, 0, 56);
        return true;
    });
    start_screen_.pack_start(*start_mark_, Gtk::PACK_SHRINK);
    start_title_ = Gtk::manage(new Gtk::Label("Start a new video"));
    start_title_->get_style_context()->add_class("big-title");
    start_screen_.pack_start(*start_title_, Gtk::PACK_SHRINK);
    start_help_ = Gtk::manage(new Gtk::Label("Import clips, music and pictures, then drag them onto the timeline."));
    start_help_->get_style_context()->add_class("dim");
    start_help_->set_line_wrap(true);
    start_help_->set_justify(Gtk::JUSTIFY_CENTER);
    start_help_->set_max_width_chars(28);
    start_screen_.pack_start(*start_help_, Gtk::PACK_SHRINK);
    auto *sb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    start_buttons_ = sb;
    sb->set_halign(Gtk::ALIGN_CENTER);
    sb->set_margin_top(6);
    auto *imp = glyph::button("import", "Import video, music and pictures (Ctrl+I)", "Import media\u2026", "accent");
    if (auto *icon = dynamic_cast<glyph::Icon *>(static_cast<Gtk::Box *>(imp->get_child())->get_children()[0]))
        icon->set_color(1, 1, 1);
    auto *opn = glyph::button("open", "Open a saved project (Ctrl+O)", "Open project\u2026", "ghost");
    auto *smp = glyph::button("sparkle", "Open a short demo project to play with", "Try a sample", "ghost");
    start_open_ = opn;
    start_sample_ = smp;
    imp->signal_clicked().connect([this] { signal_start.emit("import"); });
    opn->signal_clicked().connect([this] { signal_start.emit("open"); });
    smp->signal_clicked().connect([this] { signal_start.emit("sample"); });
    sb->pack_start(*imp, Gtk::PACK_SHRINK);
    sb->pack_start(*opn, Gtk::PACK_SHRINK);
    sb->pack_start(*smp, Gtk::PACK_SHRINK);
    start_screen_.pack_start(*sb, Gtk::PACK_SHRINK);
    recent_box_.set_halign(Gtk::ALIGN_CENTER);
    recent_box_.set_margin_top(4);
    start_screen_.pack_start(recent_box_, Gtk::PACK_SHRINK);
    start_screen_.set_no_show_all(true);
    overlay_.add_overlay(start_screen_);
    busy_.set_halign(Gtk::ALIGN_CENTER);
    busy_.set_valign(Gtk::ALIGN_CENTER);
    busy_.pack_start(busy_spin_, Gtk::PACK_SHRINK);
    busy_label_.get_style_context()->add_class("h2");
    busy_.pack_start(busy_label_, Gtk::PACK_SHRINK);
    busy_.set_no_show_all(true);
    overlay_.add_overlay(busy_);

    // In-place title editing (double-click a title on the picture).
    text_edit_.set_wrap_mode(Gtk::WRAP_WORD_CHAR);
    text_edit_.set_size_request(260, 64);
    text_edit_.set_border_width(6);
    auto *tbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
    tbox->set_border_width(6);
    tbox->pack_start(text_edit_, Gtk::PACK_EXPAND_WIDGET);
    tbox->pack_start(*dim_text("Ctrl+Enter or click away to finish \u00b7 Esc to cancel"), Gtk::PACK_SHRINK);
    text_pop_.add(*tbox);
    text_pop_.set_relative_to(handles_);
    text_pop_.set_position(Gtk::POS_BOTTOM);
    text_pop_.signal_closed().connect([this] {
        if (!text_clip_)
            return;
        const int id = text_clip_;
        text_clip_ = 0;
        const std::string t = text_edit_.get_buffer()->get_text();
        editor_.edit("Edit text", [id, t](Project &p) {
            Clip *c = p.clip(id);
            if (!c || !p.editable(id) || c->text.text == t)
                return false;
            c->text.text = t;
            const auto nl = t.find('\n');
            c->name = nl == std::string::npos ? t : t.substr(0, nl);
            if (c->name.empty())
                c->name = "Text";
            p.touch();
            return true;
        });
    });
    text_edit_.signal_key_press_event().connect(
        [this](GdkEventKey *e) {
            if (e->keyval == GDK_KEY_Escape) {
                text_clip_ = 0;
                text_pop_.popdown();
                return true;
            }
            if ((e->keyval == GDK_KEY_Return || e->keyval == GDK_KEY_KP_Enter) && (e->state & GDK_CONTROL_MASK)) {
                text_pop_.popdown();
                return true;
            }
            return false;
        },
        false);
    tbox->show_all();

    // Transport: big timecode, round play button, quality, volume, fullscreen.
    bar_.get_style_context()->add_class("transport");
    bar_.set_spacing(6);
    time_.get_style_context()->add_class("tcode");
    time_.set_xalign(0);
    duration_.get_style_context()->add_class("tcode-dim");
    duration_.set_valign(Gtk::ALIGN_CENTER);
    auto *tc = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    tc->pack_start(time_, Gtk::PACK_SHRINK);
    tc->pack_start(duration_, Gtk::PACK_SHRINK);
    bar_.pack_start(*tc, Gtk::PACK_SHRINK);
    auto *mid = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    start_ = glyph::button("prev", "Go to start (Home)");
    back_ = glyph::button("stepb", "Previous frame (Left)");
    play_ = glyph::button("play", "Play / pause (Space)", "", "playbtn");
    if (auto *icon = dynamic_cast<glyph::Icon *>(static_cast<Gtk::Box *>(play_->get_child())->get_children()[0]))
        icon->set_color(1, 1, 1);
    fwd_ = glyph::button("stepf", "Next frame (Right)");
    end_ = glyph::button("next", "Go to end (End)");
    for (auto *b : {start_, back_, play_, fwd_, end_})
        mid->pack_start(*b, Gtk::PACK_SHRINK);
    start_->signal_clicked().connect([this] { seek(0); });
    end_->signal_clicked().connect([this] { seek(editor_.project.duration()); });
    back_->signal_clicked().connect([this] { step(-1); });
    fwd_->signal_clicked().connect([this] { step(1); });
    play_->signal_clicked().connect([this] { toggle_play(); });
    // Centred in the free space, without forcing equal sides (which made
    // the panel's minimum width much larger than its contents).
    mid->set_halign(Gtk::ALIGN_CENTER);
    bar_.pack_start(*mid, Gtk::PACK_EXPAND_WIDGET);
    speed_.get_style_context()->add_class("dim");
    mid->pack_start(speed_, Gtk::PACK_SHRINK);

    full_ = glyph::button("fullscreen", "Fullscreen preview (F11)");
    full_->signal_clicked().connect([this] { signal_fullscreen.emit(); });
    bar_.pack_end(*full_, Gtk::PACK_SHRINK);
    quality_.add_item("full", "Full", "Full quality preview");
    quality_.add_item("half", "Half", "Half size: smooth on most machines. Uses the smooth-preview files when ready.");
    quality_.add_item("quarter", "Quarter", "Quarter size: smoothest. Export is always full quality.");
    quality_.set_active("half");
    quality_.signal_changed.connect([this](const std::string &q) {
        engine_->set_quality(q == "full" ? 1.0 : q == "quarter" ? 0.25 : 0.5);
    });
    bar_.pack_end(quality_, Gtk::PACK_SHRINK, 4);
    volume_.set_range(0, 100);
    volume_.set_value(100);
    volume_.set_draw_value(false);
    volume_.set_size_request(56, -1);
    volume_.get_style_context()->add_class("slim");
    volume_.set_tooltip_text("Monitor volume (not saved, not exported)");
    volume_.signal_value_changed().connect([this] { engine_->set_monitor_volume(volume_.get_value() / 100.0); });
    bar_.pack_end(volume_, Gtk::PACK_SHRINK);
    auto *vol_icon = Gtk::manage(new glyph::Icon("speaker", 14));
    vol_icon_ = vol_icon;
    vol_icon->set_color(0.85, 0.88, 0.91);
    bar_.pack_end(*vol_icon, Gtk::PACK_SHRINK);
    auto *bar_scroll = Gtk::manage(new Gtk::ScrolledWindow());
    bar_scroll->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);
    bar_scroll->set_min_content_width(160);
    bar_scroll->set_min_content_height(34);
    bar_scroll->set_propagate_natural_height(true);
    bar_scroll->add(bar_);
    pack_start(*bar_scroll, Gtk::PACK_SHRINK);

    engine_->set_quality(0.5);
    editor_.signal_changed.connect([this] {
        sync_draft_quality();
        update_start();
        edit_time_ = Clock::now();
        edit_pending_ = true;
        engine_->refresh();
        handles_.queue_draw();
        update_time();
    });
    editor_.signal_file.connect([this] { sync_draft_quality(); });
    editor_.signal_selection.connect([this] { handles_.queue_draw(); });
    editor_.signal_media_update.connect([this](const MediaUpdate &u) {
        // Thumbnails and peaks never tear down the compositor.
        if (u.needs_preview_rebuild())
            engine_->media_changed();
    });
    editor_.signal_playhead.connect([this](bool from_preview) {
        if (!from_preview)
            seek(editor_.playhead());
    });
    arm_tick(33);
    update_time();
    engine_->seek(0);
    update_start();
}

void PreviewPanel::set_recent(const std::vector<std::string> &paths) {
    for (auto *w : recent_box_.get_children()) {
        recent_box_.remove(*w);
        delete w;
    }
    int n = 0;
    for (const auto &p : paths) {
        if (n == 3 || !Glib::file_test(p, Glib::FILE_TEST_EXISTS))
            continue;
        if (n == 0) {
            auto *l = new Gtk::Label("Recent:");
            l->get_style_context()->add_class("dim");
            recent_box_.pack_start(*l, Gtk::PACK_SHRINK);
        }
        auto *b = new Gtk::Button(Glib::path_get_basename(p));
        b->get_style_context()->add_class("link-like");
        b->set_tooltip_text(p);
        b->signal_clicked().connect([this, p] { signal_start.emit("recent:" + p); });
        recent_box_.pack_start(*b, Gtk::PACK_SHRINK);
        ++n;
    }
    recent_box_.show_all();
}

void PreviewPanel::set_busy(const std::string &text) {
    is_busy_ = !text.empty();
    busy_label_.set_text(text);
    busy_.set_visible(is_busy_);
    busy_spin_.set_visible(is_busy_);
    busy_label_.set_visible(is_busy_);
    if (is_busy_)
        busy_spin_.start();
    else
        busy_spin_.stop();
    update_start();
}

void PreviewPanel::update_start() {
    const Project &p = editor_.project;
    const bool empty = p.duration() == 0 && p.media.empty() && !is_busy_;
    if (empty && !start_screen_.get_visible()) {
        for (auto *c : start_screen_.get_children())
            c->show_all();
        start_screen_.show();
    } else if (!empty && start_screen_.get_visible()) {
        start_screen_.hide();
    }
    apply_start_density();
}

void PreviewPanel::apply_start_density() {
    if (start_mark_)
        start_mark_->set_visible(!short_preview_);
    if (start_help_)
        start_help_->set_visible(!short_preview_);
    if (start_open_)
        start_open_->set_visible(!short_preview_);
    if (start_sample_)
        start_sample_->set_visible(!short_preview_ && !compact_preview_);
    recent_box_.set_visible(!short_preview_);
    start_screen_.set_spacing(short_preview_ ? 4 : 10);
    if (start_title_)
        start_title_->set_margin_top(short_preview_ ? 0 : 0);
}

void PreviewPanel::set_short(bool on) {
    if (short_preview_ == on)
        return;
    short_preview_ = on;
    apply_start_density();
    // Keep the welcome heading readable in a short pane: wrap it instead of
    // letting the start card clip against the preview edges.
    if (start_title_) {
        start_title_->set_line_wrap(true);
        start_title_->set_justify(Gtk::JUSTIFY_CENTER);
        start_title_->set_max_width_chars(on ? 18 : 28);
    }
    if (start_help_)
        start_help_->set_visible(true);
    repaint();
}

void PreviewPanel::repaint() {
    auto paint = [](auto &self, Gtk::Widget *w) -> void {
        if (!w)
            return;
        w->queue_draw();
        if (auto *box = dynamic_cast<Gtk::Container *>(w))
            for (auto *child : box->get_children())
                self(self, child);
    };
    paint(paint, this);
    area_.queue_render();
}

void PreviewPanel::mute_monitor(bool on) {
    if (on && unmuted_volume_ < 0) {
        unmuted_volume_ = volume_.get_value();
        volume_.set_value(0);
    } else if (!on && unmuted_volume_ >= 0) {
        volume_.set_value(unmuted_volume_);
        unmuted_volume_ = -1;
    }
}

bool PreviewPanel::nudge(int dx, int dy) {
    const int id = editor_.selected();
    const Clip *c = editor_.project.clip(id);
    if (!c || !editor_.project.editable(id) || (c->fit && c->kind != ClipKind::Text) ||
        !c->covers(editor_.playhead()) || editor_.project.track_of(id)->captions)
        return false;
    editor_.edit("Nudge on preview", [=](Project &p) {
        Clip *cl = p.clip(id);
        cl->xf.x += dx;
        cl->xf.y += dy;
        return true;
    }, "nudge-preview#" + std::to_string(id));
    return true;
}

void PreviewPanel::edit_text_in_place(int id) {
    const Clip *c = editor_.project.clip(id);
    double rx, ry, rw, rh;
    Box b;
    if (!c || c->kind != ClipKind::Text || !editor_.project.editable(id) || !picture_rect(rx, ry, rw, rh) ||
        !clip_box(*c, b))
        return;
    const double s = rw / editor_.project.width;
    Gdk::Rectangle r(int(rx + b.x * s), int(ry + b.y * s), std::max(1, int(b.w * s)), std::max(1, int(b.h * s)));
    text_pop_.set_pointing_to(r);
    text_edit_.get_buffer()->set_text(c->text.text);
    text_clip_ = id;
    text_pop_.popup();
    text_edit_.grab_focus();
    auto buf = text_edit_.get_buffer();
    buf->select_range(buf->begin(), buf->end());
}

void PreviewPanel::stop_two_up_worker() {
    two_up_gen_.fetch_add(1);
    if (two_up_thread_.joinable())
        two_up_thread_.join();
}

PreviewPanel::~PreviewPanel() {
    tick_.disconnect();
    two_up_.idle.disconnect();
    stop_two_up_worker();
    engine_->set_notify(nullptr);
    engine_.reset();
    if (scopes_sws_)
        sws_freeContext(scopes_sws_);
    if (display_sws_)
        sws_freeContext(display_sws_);
}

void PreviewPanel::sync_draft_quality() {
    const bool drag = editor_.dragging();
    if (drag == draft_drag_)
        return;
    draft_drag_ = drag;
    if (quality_.active() != "full")
        return;
    engine_->set_quality(drag ? 0.5 : 1.0);
    engine_->refresh();
}

void PreviewPanel::toggle_play() {
    if (engine_->playing())
        pause();
    else
        play(1.0);
}

void PreviewPanel::arm_tick(int ms) {
    if (tick_ms_ == ms && tick_.connected())
        return;
    tick_.disconnect();
    tick_ms_ = ms;
    tick_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &PreviewPanel::tick), ms);
}

void PreviewPanel::play(double speed) {
    if (speed > 0 && editor_.playhead() >= editor_.project.duration() - editor_.project.frame_time(1))
        seek(0);
    if (on_play)
        on_play();
    engine_->play(speed);
    arm_tick(33);
    update_play_button();
}

void PreviewPanel::pause() {
    engine_->pause();
    update_play_button();
    editor_.set_playhead(engine_->position(), true);
    arm_tick(33);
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
    editor_.analyzer.set_paused(true);
    seek_time_ = Clock::now();
    shown_seek_ = engine_->seek(t);
    if (!tick_.connected())
        arm_tick(33);
    if (editor_.playhead() != t)
        editor_.set_playhead(t, true);
    update_time();
}

void PreviewPanel::set_quality(const std::string &id) { quality_.set_active(id); }

void PreviewPanel::set_compact(bool on) {
    compact_preview_ = on;
    duration_.set_visible(!on);
    quality_.set_visible(!on);
    volume_.set_visible(!on);
    if (vol_icon_)
        vol_icon_->set_visible(!on);
    if (start_)
        start_->set_visible(!on);
    if (end_)
        end_->set_visible(!on);
    speed_.set_visible(!on);
    overlay_.set_margin_start(on ? 4 : 14);
    overlay_.set_margin_top(on ? 2 : 12);
    overlay_.set_margin_bottom(on ? 2 : 12);
    area_.set_size_request(on ? 160 : 200, on ? 72 : 120);
    set_size_request(-1, on ? 140 : -1);
    if (start_buttons_)
        start_buttons_->set_orientation(Gtk::ORIENTATION_VERTICAL);
    if (start_sample_)
        start_sample_->set_visible(!on);
    apply_start_density();
    queue_draw();
}

void PreviewPanel::set_compare(bool on) {
    compare_ = on;
    engine_->set_compare(on);
    handles_.queue_draw();
}

void PreviewPanel::set_safe_area(bool on) {
    safe_area_ = on;
    handles_.queue_draw();
}

void PreviewPanel::set_exposure_overlay(const std::string &mode, double zebra_ire) {
    if (mode == overlay_mode_ && zebra_ire == zebra_ire_)
        return;
    overlay_mode_ = mode;
    zebra_ire_ = zebra_ire;
    engine_->refresh();  // show the current frame again, with or without
}

void PreviewPanel::on_frame() {
    PreviewFrame f = engine_->take();
    if (!f.frame)
        return;
    if (engine_->playing())
        editor_.set_playhead(f.time, true);
    sync_draft_quality();
    auto grade_copy = [&](FramePtr &pic) {
        if (!pic || !f.lut)
            return;
        if (av_frame_make_writable(pic.get()) >= 0)
            apply_lut_frame(pic.get(), *f.lut);
    };
    if (on_picture) {
        if (f.frame->format == AV_PIX_FMT_RGBA) {
            if (f.lut) {
                FramePtr graded = ref_frame(f.frame.get());
                grade_copy(graded);
                on_picture(graded.get());
            } else {
                on_picture(f.frame.get());
            }
        } else {
            // Scopes still read RGBA. Reuse the scaler while the window is open.
            FramePtr rgba = make_frame();
            rgba->width = f.frame->width;
            rgba->height = f.frame->height;
            rgba->format = AV_PIX_FMT_RGBA;
            if (av_frame_get_buffer(rgba.get(), 32) >= 0 &&
                scale_rgba(scopes_sws_, scopes_sws_w_, scopes_sws_h_, scopes_sws_fmt_, f.frame.get(), rgba.get())) {
                grade_copy(rgba);
                on_picture(rgba.get());
            }
        }
    }
    const int phase = engine_->playing() ? (zebra_phase_ += 2) : 0;
    area_.set_overlay(overlay_mode_, zebra_ire_, phase);
    double scan = 0;
    bool chroma = false;
    int cr = 0, cg = 255, cb = 0;
    double csim = 0.18, cblend = 0.08, cspill = 0.4;
    int media_n = 0;
    for (const auto &layer : editor_.project.layers_at(f.time)) {
        if (!layer.clip)
            continue;
        scan = std::max(scan, clip_crt_scan(*layer.clip));
        if (layer.clip->kind == ClipKind::Media)
            ++media_n;
        if (const Effect *e = layer.clip->effect("chroma"); e && e->enabled) {
            chroma = true;
            cr = int(std::lround(effect_value(*e, "r")));
            cg = int(std::lround(effect_value(*e, "g")));
            cb = int(std::lround(effect_value(*e, "b")));
            csim = effect_value(*e, "similarity") / 100.0;
            cblend = effect_value(*e, "blend") / 100.0;
            cspill = effect_value(*e, "spill") / 100.0;
        }
    }
    // Shader scanlines; the compositor already keys chroma on the CPU / graph
    // path, so the preview shader must not key a second time.
    area_.set_scanlines(area_.shaders_ok() ? scan : 0);
    area_.set_chroma(false, cr, cg, cb, csim, cblend, cspill);
    (void)chroma;
    (void)media_n;
    if (!area_.shaders_ok() && scan > 0.01 && f.frame)
        apply_crt_scanlines(f.frame.get(), scan);
    area_.set_lut(area_.shaders_ok() && !f.mixed_grade ? f.lut : nullptr);
    if (f.mixed_grade && area_.shaders_ok() && f.layer_a && f.layer_b) {
        area_.show_mixed(std::move(f.layer_a), std::move(f.layer_b), f.lut, f.lut_b, f.mix, f.lut_post);
        area_.show_mixed_alpha(std::move(f.alpha_a), std::move(f.alpha_b));
    } else if (!area_.shaders_ok() || (f.frame && f.frame->format != AV_PIX_FMT_RGBA && !area_.shaders_ok())) {
        grade_copy(f.frame);
        if (f.frame && f.frame->format != AV_PIX_FMT_RGBA) {
            FramePtr rgba = make_frame();
            rgba->width = f.frame->width;
            rgba->height = f.frame->height;
            rgba->format = AV_PIX_FMT_RGBA;
            if (av_frame_get_buffer(rgba.get(), 32) >= 0 &&
                scale_rgba(display_sws_, display_sws_w_, display_sws_h_, display_sws_fmt_, f.frame.get(), rgba.get()))
                f.frame = std::move(rgba);
        }
        if (f.compare && f.before && f.frame && f.before->width == f.frame->width) {
            av_frame_make_writable(f.frame.get());
            const int half = std::clamp(int(f.frame->width * f.compare_split), 0, f.frame->width);
            for (int y = 0; y < f.frame->height; ++y) {
                std::uint8_t *dst = f.frame->data[0] + std::ptrdiff_t(y) * f.frame->linesize[0];
                const std::uint8_t *src = f.before->data[0] + std::ptrdiff_t(y) * f.before->linesize[0];
                std::memcpy(dst, src, std::size_t(half) * 4);
            }
        }
        if (overlay_mode_ != "off" && f.frame->format == AV_PIX_FMT_RGBA && av_frame_make_writable(f.frame.get()) >= 0) {
            if (overlay_mode_ == "zebra")
                lve::apply_zebra(f.frame.get(), zebra_ire_, phase);
            else
                lve::apply_false_colour(f.frame.get());
        }
        area_.show_frame(std::move(f.frame));
    } else if (f.compare && f.before) {
        area_.show_compare(std::move(f.frame), std::move(f.before), f.compare_split);
    } else {
        area_.show_frame(std::move(f.frame));
    }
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
    time_.set_text(format_timecode(editor_.playhead(), fps));
    duration_.set_text("/ " + format_timecode(p.duration(), fps));
}

void PreviewPanel::update_play_button() {
    const bool on = engine_->playing();
    glyph::set_button_glyph(*play_, on ? "pause" : "play");
    const double s = engine_->speed();
    if (on && s != 1.0)
        speed_.set_text((s > 0 ? "\u25b6 " : "\u25c0 ") + std::to_string(int(std::fabs(s))) + "\u00d7");
    else
        speed_.set_text("");
}

bool PreviewPanel::tick() {
    sync_draft_quality();
    if (engine_->take_ended()) {
        update_play_button();
        editor_.set_playhead(engine_->position(), true);
    }
    if (engine_->playing())
        update_time();
    // Meters fall back slowly. Only repaint while something moves: with a
    // GtkGLArea in the toplevel, GTK3 repaints the whole window for any
    // queue_draw, so an unconditional 30 Hz repaint burned a CPU core while
    // paused (review-1 P1).
    bool live = engine_->playing();
    for (int ch = 0; ch < 2; ++ch) {
        const float v = engine_->playing() ? engine_->meter(ch) : 0.f;
        float h = std::max(v, peak_hold_[ch] * 0.85f);
        if (h < 0.001f) h = 0.f;
        if (h > 0.f) live = true;
        peak_hold_[ch] = h;
    }
    if (live || meters_dirty_) {
        meters_.queue_draw();
        // One more paint after the meters reach zero, then stay quiet.
        meters_dirty_ = live;
    }
    // Idle: 4 Hz is enough for the playhead-ended check; 30 Hz burned CPU
    // while paused (the GtkGLArea toplevel still woke for every timeout).
    const int want = (engine_->playing() || live || meters_dirty_) ? 33 : 0;
    if (want == 0) {
        tick_.disconnect();
        tick_ms_ = 0;
        return false;
    }
    if (want != tick_ms_) {
        arm_tick(want);
        return false;
    }
    return true;
}

bool PreviewPanel::on_meter_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    // Slim segmented meters inside the monitor, beside the picture.
    const int h = meters_.get_allocated_height();
    double rx, ry, rw, rh;
    double top = 16, height = h - 32;
    if (picture_rect(rx, ry, rw, rh)) {
        top = 12 + ry + rh * 0.1;
        height = rh * 0.8;
    }
    const int n = 24;
    for (int ch = 0; ch < 2; ++ch) {
        const double x = 3 + ch * 8;
        const float v = peak_hold_[ch];
        const double db = v > 1e-6f ? 20 * std::log10(v) : -90;
        const double frac = std::clamp((db + 60) / 60, 0.0, 1.0);
        theme::rounded_rect(cr, x, top, 5, height, 2.5);
        cr->set_source_rgba(1, 1, 1, 0.07);
        cr->fill();
        for (int k = 0; k < n; ++k) {
            if (double(k) / n >= frac)
                break;
            const double kdb = -60 + 60.0 * k / n;
            theme::Rgb c = kdb < -12 ? theme::kAccentHi : kdb < -3 ? theme::Rgb{0.98, 0.80, 0.2} : theme::Rgb{0.98, 0.3, 0.25};
            cr->set_source_rgba(c.r, c.g, c.b, 0.92);
            cr->rectangle(x, top + height - (k + 1) * height / n + 0.8, 5, height / n - 1.6);
            cr->fill();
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

bool PreviewPanel::clip_box(const Clip &c0, Box &out) {
    const Project &p = editor_.project;
    // Captions sit where their track puts them, in its style.
    const Track *ct = p.track_of(c0.id);
    const Clip c = ct && ct->captions && c0.kind == ClipKind::Text ? caption_view(p, *ct, c0) : c0;
    if (c.kind == ClipKind::Text) {
        int w = 0, h = 0;
        text_size(framed_text(c.text, p.width), c.xf.scale, w, h);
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
    // Round the picture's corners: paint the monitor colour outside a
    // rounded rectangle, then a faint rim.
    {
        const auto bg = theme::kMonitorBg;
        cr->save();
        cr->set_fill_rule(Cairo::FILL_RULE_EVEN_ODD);
        cr->rectangle(rx - 1, ry - 1, rw + 2, rh + 2);
        theme::rounded_rect(cr, rx, ry, rw, rh, 8);
        cr->set_source_rgb(bg.r, bg.g, bg.b);
        cr->fill();
        cr->restore();
        theme::rounded_rect(cr, rx + 0.5, ry + 0.5, rw - 1, rh - 1, 8);
        cr->set_source_rgba(1, 1, 1, 0.10);
        cr->set_line_width(1);
        cr->stroke();
    }
    if (track_mode_) {
        const Project &p = editor_.project;
        const double s = rw / std::max(1, p.width);
        cr->set_source_rgba(0.30, 0.85, 0.45, 0.95);
        cr->set_line_width(2);
        cr->rectangle(rx + track_box_.x * s, ry + track_box_.y * s, track_box_.w * s, track_box_.h * s);
        cr->stroke();
        theme::pill(cr, handles_, rx + 10, ry + 10, "Drag a box around the subject", {0.92, 0.94, 0.96}, 8);
    }
    if (two_up_.on && (two_up_.pa || two_up_.pb)) {
        // FW7: outgoing and incoming frames side by side over the picture.
        cr->save();
        theme::rounded_rect(cr, rx, ry, rw, rh, 8);
        cr->set_source_rgb(0.04, 0.05, 0.06);
        cr->fill();
        const double gap = 8, half = (rw - 3 * gap) / 2;
        for (int i = 0; i < 2; ++i) {
            const auto &pb = i == 0 ? two_up_.pa : two_up_.pb;
            const double x = rx + gap + i * (half + gap);
            double ih = half * p.height / std::max(1, p.width);
            const double y = ry + (rh - ih) / 2;
            if (pb) {
                cr->save();
                cr->translate(x, y);
                cr->scale(half / pb->get_width(), ih / pb->get_height());
                Gdk::Cairo::set_source_pixbuf(cr, pb, 0, 0);
                cr->paint();
                cr->restore();
            }
            cr->rectangle(x + 0.5, y + 0.5, half - 1, ih - 1);
            cr->set_source_rgba(1, 1, 1, i == 0 ? 0.25 : 0.6);
            cr->set_line_width(1);
            cr->stroke();
            theme::text(cr, handles_, x + 4, y + ih + 6, i == 0 ? two_up_.la : two_up_.lb, 9, true, 1, 1, 1, 0.9, 'l', half - 8);
        }
        cr->restore();
        return true;
    }
    if (compare_) {
        // Draggable Before / After divider with a round grip.
        const double x = std::floor(rx + rw * split_) + 0.5;
        cr->set_source_rgba(1, 1, 1, 0.9);
        cr->set_line_width(2);
        cr->move_to(x, ry);
        cr->line_to(x, ry + rh);
        cr->stroke();
        cr->arc(x, ry + rh / 2, 13, 0, 2 * M_PI);
        cr->set_source_rgb(1, 1, 1);
        cr->fill();
        cr->set_source_rgb(0.15, 0.17, 0.2);
        cr->set_line_width(1.6);
        cr->move_to(x - 4, ry + rh / 2 - 4);
        cr->line_to(x - 8, ry + rh / 2);
        cr->line_to(x - 4, ry + rh / 2 + 4);
        cr->move_to(x + 4, ry + rh / 2 - 4);
        cr->line_to(x + 8, ry + rh / 2);
        cr->line_to(x + 4, ry + rh / 2 + 4);
        cr->stroke();
        if (split_ > 0.08)
            theme::pill(cr, handles_, rx + 10, ry + 10, "Before", {0.92, 0.94, 0.96}, 8);
        if (split_ < 0.92)
            theme::pill(cr, handles_, rx + rw - 62, ry + 10, "After", {0.92, 0.94, 0.96}, 8);
    }
    const Clip *c = p.clip(editor_.selected());
    if (!c || !c->covers(editor_.playhead()) || p.track_of(c->id)->kind == TrackKind::Audio)
        return false;
    const bool movable = (!c->fit || c->kind == ClipKind::Text) && !p.track_of(c->id)->captions;
    if (safe_area_) {
        // Title-safe (90%) guide, from the View menu.
        std::vector<double> dash = {4, 4};
        cr->set_dash(dash, 0);
        cr->set_source_rgba(1, 1, 1, 0.22);
        cr->set_line_width(1);
        cr->rectangle(rx + rw * 0.05 + 0.5, ry + rh * 0.05 + 0.5, rw * 0.9, rh * 0.9);
        cr->stroke();
        cr->unset_dash();
    }
    const auto acc = theme::kAccentHi;
    if (dragging_ && (guide_x_ || guide_y_)) {
        // Centre guides while a drag snaps to them.
        cr->set_source_rgba(acc.r, acc.g, acc.b, 0.8);
        cr->set_line_width(1);
        if (guide_x_) {
            cr->move_to(std::floor(rx + rw / 2) + 0.5, ry);
            cr->line_to(std::floor(rx + rw / 2) + 0.5, ry + rh);
        }
        if (guide_y_) {
            cr->move_to(rx, std::floor(ry + rh / 2) + 0.5);
            cr->line_to(rx + rw, std::floor(ry + rh / 2) + 0.5);
        }
        cr->stroke();
    }
    Box b;
    if (!clip_box(*c, b))
        return false;
    const double x = rx + b.x * s, y = ry + b.y * s, w = b.w * s, h = b.h * s;
    cr->set_source_rgba(acc.r, acc.g, acc.b, 0.95);
    cr->set_line_width(1.5);
    if (!movable) {
        std::vector<double> dash = {6, 4};
        cr->set_dash(dash, 0);
    }
    cr->rectangle(std::floor(x) + 0.5, std::floor(y) + 0.5, std::round(w), std::round(h));
    cr->stroke();
    cr->unset_dash();
    if (movable) {
        for (int i = 0; i < 4; ++i) {
            const double cx = i & 1 ? x + w : x, cy = i & 2 ? y + h : y;
            cr->arc(cx, cy, 5, 0, 2 * M_PI);
            cr->set_source_rgb(1, 1, 1);
            cr->fill_preserve();
            cr->set_source_rgb(acc.r * 0.7, acc.g * 0.7, acc.b * 0.7);
            cr->set_line_width(1.5);
            cr->stroke();
        }
        if (c->kind == ClipKind::Text && !dragging_ && h > 10)
            theme::pill(cr, handles_, x, std::max(ry + 2, y - 24), "Double-click to type", {0.92, 0.94, 0.96}, 7.5,
                        false);
    }
    return false;
}

void PreviewPanel::set_track_mode(bool on) {
    track_mode_ = on;
    track_drag_ = false;
    handles_.queue_draw();
}

bool PreviewPanel::on_press(GdkEventButton *e) {
    if (e->button != 1)
        return false;
    handles_.grab_focus();
    if (track_mode_) {
        double rx, ry, rw, rh;
        if (!picture_rect(rx, ry, rw, rh))
            return true;
        track_drag_ = true;
        track_x0_ = e->x;
        track_y0_ = e->y;
        const Project &p = editor_.project;
        track_box_.x = int(std::lround((e->x - rx) / rw * p.width));
        track_box_.y = int(std::lround((e->y - ry) / rh * p.height));
        track_box_.w = 8;
        track_box_.h = 8;
        handles_.queue_draw();
        return true;
    }
    double rx, ry, rw, rh;
    if (compare_ && e->type == GDK_BUTTON_PRESS && picture_rect(rx, ry, rw, rh) &&
        std::fabs(e->x - (rx + rw * split_)) < 14) {
        split_drag_ = true;
        return true;
    }
    int corner = -1;
    const int id = hit(e->x, e->y, &corner);
    if (e->type == GDK_2BUTTON_PRESS) {
        const Clip *c = editor_.project.clip(id);
        if (c && c->kind == ClipKind::Text) {
            if (dragging_) {
                dragging_ = false;
                editor_.end_drag();
            }
            edit_text_in_place(id);
            signal_edit_text.emit();
        }
        return true;
    }
    if (e->type != GDK_BUTTON_PRESS)
        return true;
    editor_.select(id);
    const Clip *c = editor_.project.clip(id);
    if (!c || !editor_.project.editable(id) || (c->fit && c->kind != ClipKind::Text) ||
        editor_.project.track_of(id)->captions)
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
    if (track_mode_ && track_drag_) {
        const Project &p = editor_.project;
        const int x1 = int(std::lround((track_x0_ - rx) / rw * p.width));
        const int y1 = int(std::lround((track_y0_ - ry) / rh * p.height));
        const int x2 = int(std::lround((e->x - rx) / rw * p.width));
        const int y2 = int(std::lround((e->y - ry) / rh * p.height));
        track_box_.x = std::min(x1, x2);
        track_box_.y = std::min(y1, y2);
        track_box_.w = std::max(8, std::abs(x2 - x1));
        track_box_.h = std::max(8, std::abs(y2 - y1));
        handles_.queue_draw();
        return true;
    }
    if (split_drag_) {
        split_ = std::clamp((e->x - rx) / rw, 0.0, 1.0);
        engine_->set_compare_split(split_);
        handles_.queue_draw();
        return true;
    }
    if (!dragging_) {
        if (compare_ && std::fabs(e->x - (rx + rw * split_)) < 14) {
            if (auto win = handles_.get_window())
                win->set_cursor(Gdk::Cursor::create(get_display(), "col-resize"));
            return false;
        }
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
                guide_x_ = std::fabs(nx - (pw / 2.0 - b.w / 2)) < 0.5;
                guide_y_ = std::fabs(ny - (ph / 2.0 - b.h / 2)) < 0.5;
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
    split_drag_ = false;
    guide_x_ = guide_y_ = false;
    if (track_drag_) {
        track_drag_ = false;
        signal_track_box.emit();
        handles_.queue_draw();
        return true;
    }
    if (dragging_) {
        dragging_ = false;
        editor_.end_drag();
        handles_.queue_draw();
    } else {
        editor_.end_drag();  // after Esc cancelled it
    }
    return true;
}

bool PreviewPanel::cancel_drag() {
    if (!dragging_)
        return false;
    dragging_ = false;
    guide_x_ = guide_y_ = false;
    handles_.queue_draw();
    return true;
}

// ---------------------------------------------------------------- FW7 two-up

void PreviewPanel::show_two_up(Micros a, Micros b, const std::string &la, const std::string &lb) {
    two_up_.on = true;
    two_up_.a = a;
    two_up_.b = b;
    two_up_.la = la;
    two_up_.lb = lb;
    // Render after the drag settles a little (a frame each is a decode).
    if (!two_up_.idle.connected())
        two_up_.idle = Glib::signal_timeout().connect([this] {
            render_two_up();
            return false;
        }, 60);
    handles_.queue_draw();
}

void PreviewPanel::hide_two_up() {
    two_up_.idle.disconnect();
    stop_two_up_worker();
    two_up_ = TwoUp{};
    handles_.queue_draw();
}

void PreviewPanel::render_two_up() {
    if (!two_up_.on)
        return;
    double rx, ry, rw, rh;
    const int w = picture_rect(rx, ry, rw, rh) ? std::max(160, int(rw / 2)) : 480;
    // Each clip's own frame: transitions left out (a crossfade would mix
    // the two sides of the cut). Snapshot shares unchanged tracks.
    Project q;
    {
        std::lock_guard<std::mutex> lock(editor_.mutex);
        History::assign_sharing(q, editor_.project);
    }
    for (auto &t : q.tracks)
        for (auto &c : t.clips)
            c.transition = 0;
    const Micros a = two_up_.a, b = two_up_.b;
    const bool need_a = a != two_up_.shown_a || !two_up_.pa;
    const bool need_b = b != two_up_.shown_b || !two_up_.pb;
    if (!need_a && !need_b)
        return;
    stop_two_up_worker();
    const std::uint64_t gen = two_up_gen_.load();
    two_up_.gen = gen;
    two_up_thread_ = std::thread([this, q, a, b, w, need_a, need_b, gen] {
        ui::FrameRgba ra, rb;
        if (need_a)
            ra = ui::frame_rgba(q, a, w);
        if (need_b)
            rb = ui::frame_rgba(q, b, w);
        if (two_up_gen_.load() != gen)
            return;
        {
            std::lock_guard<std::mutex> lock(two_up_mutex_);
            if (need_a) {
                two_up_ra_ = std::move(ra);
                two_up_ready_a_ = a;
            }
            if (need_b) {
                two_up_rb_ = std::move(rb);
                two_up_ready_b_ = b;
            }
        }
        two_up_dispatch_.emit();
    });
}

void PreviewPanel::two_up_ready() {
    if (!two_up_.on)
        return;
    ui::FrameRgba ra, rb;
    Micros a = -1, b = -1;
    {
        std::lock_guard<std::mutex> lock(two_up_mutex_);
        ra = std::move(two_up_ra_);
        rb = std::move(two_up_rb_);
        a = two_up_ready_a_;
        b = two_up_ready_b_;
    }
    if (a == two_up_.a && ra.w > 0) {
        two_up_.pa = ui::pixbuf_from_rgba(ra);
        two_up_.shown_a = a;
    }
    if (b == two_up_.b && rb.w > 0) {
        two_up_.pb = ui::pixbuf_from_rgba(rb);
        two_up_.shown_b = b;
    }
    handles_.queue_draw();
    if (two_up_.a != two_up_.shown_a || two_up_.b != two_up_.shown_b)
        show_two_up(two_up_.a, two_up_.b, two_up_.la, two_up_.lb);
}
