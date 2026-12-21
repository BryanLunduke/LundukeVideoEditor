// SPDX-License-Identifier: GPL-3.0-or-later
#include "source_monitor.hpp"

#include "glyphs.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace lve;

SourceMonitor::SourceMonitor() : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4) {
    render_dispatch_.connect(sigc::mem_fun(*this, &SourceMonitor::frame_ready));
    get_style_context()->add_class("lve-panel");
    get_style_context()->add_class("lve-source");
    set_border_width(6);
    set_can_focus(true);
    auto *cap = Gtk::manage(new Gtk::Label("SOURCE"));
    cap->get_style_context()->add_class("cap");
    title_.set_xalign(0);
    title_.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    auto *x = glyph::button("x", "Close the source monitor");
    x->signal_clicked().connect([this] { close(); });
    header_.pack_start(*cap, Gtk::PACK_SHRINK);
    header_.pack_start(title_, Gtk::PACK_EXPAND_WIDGET);
    header_.pack_end(*x, Gtk::PACK_SHRINK);
    pack_start(header_, Gtk::PACK_SHRINK);

    view_.set_size_request(280, 158);
    view_.add_events(Gdk::BUTTON_PRESS_MASK);
    view_.signal_draw().connect(sigc::mem_fun(*this, &SourceMonitor::on_frame_draw));
    view_.signal_button_press_event().connect([this](GdkEventButton *) {
        grab_focus();
        return true;
    });
    pack_start(view_, Gtk::PACK_EXPAND_WIDGET);

    bar_.set_size_request(-1, 22);
    bar_.add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
    bar_.signal_draw().connect(sigc::mem_fun(*this, &SourceMonitor::on_bar_draw));
    bar_.signal_button_press_event().connect([this](GdkEventButton *e) {
        bar_drag_ = true;
        grab_focus();
        bar_seek(e->x);
        return true;
    });
    bar_.signal_motion_notify_event().connect([this](GdkEventMotion *e) {
        if (bar_drag_)
            bar_seek(e->x);
        return true;
    });
    bar_.signal_button_release_event().connect([this](GdkEventButton *) {
        bar_drag_ = false;
        return true;
    });
    pack_start(bar_, Gtk::PACK_SHRINK);

    time_.get_style_context()->add_class("tcode");
    range_.get_style_context()->add_class("tcode-dim");
    auto *bi = Gtk::manage(new Gtk::Button("In"));
    bi->set_tooltip_text("Mark In (I)");
    bi->signal_clicked().connect([this] { mark_in(); });
    auto *bo = Gtk::manage(new Gtk::Button("Out"));
    bo->set_tooltip_text("Mark Out (O)");
    bo->signal_clicked().connect([this] { mark_out(); });
    auto *sb = glyph::button("stepb", "Back one frame (\u2190)");
    sb->signal_clicked().connect([this] { step(-1); });
    play_btn_ = glyph::button("play", "Play / pause (Space); J / K / L shuttle");
    play_btn_->signal_clicked().connect([this] { toggle_play(); });
    auto *sf = glyph::button("stepf", "Forward one frame (\u2192)");
    sf->signal_clicked().connect([this] { step(1); });
    auto *ins = Gtk::manage(new Gtk::Button("Insert"));
    ins->set_tooltip_text("Insert In\u2013Out at the playhead; later clips move right (,)");
    ins->signal_clicked().connect([this] { signal_edit.emit(false); });
    auto *ovr = Gtk::manage(new Gtk::Button("Overwrite"));
    ovr->set_tooltip_text("Lay In\u2013Out over the timeline at the playhead (.)");
    ovr->get_style_context()->add_class("accent");
    ovr->signal_clicked().connect([this] { signal_edit.emit(true); });
    for (Gtk::Button *b : {bi, bo})
        b->get_style_context()->add_class("flat");
    controls_.pack_start(time_, Gtk::PACK_SHRINK);
    controls_.pack_start(*sb, Gtk::PACK_SHRINK);
    controls_.pack_start(*play_btn_, Gtk::PACK_SHRINK);
    controls_.pack_start(*sf, Gtk::PACK_SHRINK);
    speed_label_.get_style_context()->add_class("tcode");
    speed_label_.set_tooltip_text("Shuttle speed (J / K / L)");
    controls_.pack_start(speed_label_, Gtk::PACK_SHRINK);
    controls_.pack_end(*bo, Gtk::PACK_SHRINK);
    controls_.pack_end(*bi, Gtk::PACK_SHRINK);
    pack_start(controls_, Gtk::PACK_SHRINK);

    // Targets, then the range and the two edits.
    auto *lv = Gtk::manage(new Gtk::Label("Picture"));
    auto *la = Gtk::manage(new Gtk::Label("Sound"));
    lv->get_style_context()->add_class("dim");
    la->get_style_context()->add_class("dim");
    targets_.pack_start(*lv, Gtk::PACK_SHRINK);
    targets_.pack_start(vtarget_, Gtk::PACK_EXPAND_WIDGET);
    targets_.pack_start(*la, Gtk::PACK_SHRINK);
    targets_.pack_start(atarget_, Gtk::PACK_EXPAND_WIDGET);
    pack_start(targets_, Gtk::PACK_SHRINK);
    auto *acts = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    range_.set_xalign(0);
    range_.set_ellipsize(Pango::ELLIPSIZE_END);
    acts->pack_start(range_, Gtk::PACK_EXPAND_WIDGET);
    acts->pack_end(*ovr, Gtk::PACK_SHRINK);
    acts->pack_end(*ins, Gtk::PACK_SHRINK);
    pack_start(*acts, Gtk::PACK_SHRINK);
    signal_key_press_event().connect([this](GdkEventKey *e) { return handle_key(e); }, false);
    update_labels();
    show_all_children();
}

SourceMonitor::~SourceMonitor() {
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        render_quit_ = true;
    }
    render_cv_.notify_all();
    if (render_thread_.joinable())
        render_thread_.join();
    play_.disconnect();
    sound_.stop();
}

Micros SourceMonitor::length() const {
    if (media_.type == MediaType::Image)
        return 5 * kSecond;
    return std::max<Micros>(0, media_.duration);
}

Micros SourceMonitor::frame_len() const { return Micros(std::llround(kSecond / std::max(1.0, fps_))); }

void SourceMonitor::open(const MediaItem &m, double project_fps, Micros in, Micros out, Micros pos) {
    pause();
    {
        std::lock_guard<std::mutex> rlock(render_mutex_);
        comp_.reset();
    }
    media_ = m;
    fps_ = m.fps > 1 ? m.fps : project_fps;
    in_ = in;
    out_ = out;
    // A one-clip project at a small size, so the compositor gives the same
    // picture (colour, rotation, interpretation) as the timeline.
    std::unique_lock<std::mutex> rlock(render_mutex_);
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        ++render_gen_;
    }
    frame_.reset();
    proj_ = Project{};
    const int sw = m.width > 0 ? m.width : 1280, sh = m.height > 0 ? m.height : 720;
    const double k = std::min(1.0, 640.0 / std::max(sw, sh));
    proj_.width = std::max(16, int(sw * k) & ~1);
    proj_.height = std::max(16, int(sh * k) & ~1);
    const int t = proj_.add_track(TrackKind::Video, "Source");
    Clip c;
    c.kind = m.type == MediaType::Image ? ClipKind::Image : ClipKind::Media;
    c.path = m.path;
    c.name = m.name;
    c.in = 0;
    c.out = length();
    c.source_length = m.type == MediaType::Image ? 0 : m.duration;
    if (m.type != MediaType::Audio)
        proj_.add_clip(t, c);
    CompositorOptions o;
    o.out_format = AV_PIX_FMT_RGBA;
    o.fast_scaling = true;
    o.preview = true;
    try {
        comp_ = std::make_unique<Compositor>(proj_, o);
    } catch (const std::exception &) {
        comp_.reset();
    }
    rlock.unlock();
    title_.set_text(m.name);
    set_tooltip_text(m.path);
    show();
    seek(pos);
}

void SourceMonitor::close() {
    pause();
    {
        std::lock_guard<std::mutex> rlock(render_mutex_);
        std::lock_guard<std::mutex> lock(request_mutex_);
        ++render_gen_;
        comp_.reset();
    }
    frame_.reset();
    media_ = MediaItem{};
    hide();
    signal_closed.emit();
}

void SourceMonitor::render() {
    // The picture comes from the worker (item 11); the last one stays up
    // until then.
    if (media_.type == MediaType::Audio)
        frame_.reset();
    else if (comp_) {
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            render_wanted_ = true;
            render_at_ = std::min(pos_, std::max<Micros>(0, length() - 1));
        }
        if (!render_thread_.joinable())
            render_thread_ = std::thread([this] { render_worker(); });
        render_cv_.notify_all();
    }
    view_.queue_draw();
    bar_.queue_draw();
    update_labels();
}

void SourceMonitor::render_worker() {
    for (;;) {
        Micros at;
        std::uint64_t gen;
        {
            std::unique_lock<std::mutex> lock(request_mutex_);
            render_cv_.wait(lock, [&] { return render_quit_ || render_wanted_; });
            if (render_quit_)
                return;
            render_wanted_ = false;
            at = render_at_;
            gen = render_gen_;
        }
        std::vector<std::uint8_t> rgba;
        int w = 0, hgt = 0;
        {
            std::lock_guard<std::mutex> lock(render_mutex_);
            if (!comp_)
                continue;
            try {
                FramePtr f = comp_->render(at);
                if (f && f->width > 0) {
                    w = f->width;
                    hgt = f->height;
                    rgba.resize(std::size_t(w) * hgt * 4);
                    for (int y = 0; y < hgt; ++y)
                        std::memcpy(rgba.data() + std::size_t(y) * w * 4, f->data[0] + std::ptrdiff_t(y) * f->linesize[0],
                                    std::size_t(w) * 4);
                }
            } catch (const std::exception &) {
            }
        }
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            done_rgba_ = std::move(rgba);
            done_w_ = w;
            done_h_ = hgt;
            done_gen_ = gen;
            done_ = true;
        }
        render_dispatch_.emit();
    }
}

void SourceMonitor::frame_ready() {
    std::vector<std::uint8_t> rgba;
    int w, hgt;
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        if (!done_ || done_gen_ != render_gen_)
            return;  // for media closed since
        done_ = false;
        rgba.swap(done_rgba_);
        w = done_w_;
        hgt = done_h_;
    }
    if (w <= 0) {
        frame_.reset();
    } else {
        frame_ = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB, true, 8, w, hgt);
        for (int y = 0; y < hgt; ++y)
            std::memcpy(frame_->get_pixels() + std::ptrdiff_t(y) * frame_->get_rowstride(),
                        rgba.data() + std::size_t(y) * w * 4, std::size_t(w) * 4);
    }
    view_.queue_draw();
}

void SourceMonitor::update_labels() {
    time_.set_text(format_timecode(pos_, fps_));
    if (!loaded()) {
        range_.set_text("");
        return;
    }
    char b[96];
    std::snprintf(b, sizeof b, "%.2f s marked", double(out() - in()) / kSecond);
    range_.set_text(b);
}

void SourceMonitor::seek(Micros t) {
    pos_ = std::clamp<Micros>(t, 0, std::max<Micros>(0, length() - frame_len()));
    render();
}

void SourceMonitor::step(int frames) {
    if (playing())
        pause();
    seek(pos_ + frames * frame_len());
}

void SourceMonitor::mark_in() {
    in_ = pos_;
    if (out_ >= 0 && out_ <= in_)
        out_ = -1;
    render();
}

void SourceMonitor::mark_out() {
    out_ = std::min(length(), pos_ + frame_len());  // Out includes this frame
    if (in_ >= 0 && in_ >= out_)
        in_ = -1;
    render();
}

void SourceMonitor::clear_marks() {
    in_ = out_ = -1;
    render();
}

void SourceMonitor::toggle_play() {
    if (playing())
        pause();
    else
        play(1.0);
}

void SourceMonitor::pause() {
    const bool was = playing();
    play_.disconnect();
    sound_.stop();
    if (play_btn_)
        glyph::set_button_glyph(*play_btn_, "play");
    speed_label_.set_text("");
    if (was && loaded()) {
        // Stop on the frame being heard.
        const Micros f = frame_len();
        seek(Micros(std::llround(double(pos_) / double(f))) * f);
    }
}

void SourceMonitor::shuttle(int dir) {
    if (dir == 0) {
        pause();
        return;
    }
    double s = playing() ? speed_ : 0;
    if (dir > 0)
        s = s <= 0 ? 1 : std::min(4.0, s * 2);
    else
        s = s >= 0 ? -1 : std::max(-4.0, s * 2);
    play(s);
}

void SourceMonitor::play(double speed) {
    if (speed == 0) {
        pause();
        return;
    }
    if (!loaded() || media_.type == MediaType::Image)
        return;
    play_.disconnect();
    const Micros end = std::max<Micros>(0, length() - frame_len());
    if (speed > 0 && pos_ >= end)
        pos_ = 0;
    if (speed < 0 && pos_ <= 0)
        pos_ = end;
    speed_ = speed;
    // The sound sets the time; the picture follows it.
    sound_.play(media_.path, pos_, speed, length(), media_.has_audio);
    glyph::set_button_glyph(*play_btn_, "pause");
    if (speed != 1.0) {
        char b[32];
        std::snprintf(b, sizeof b, "%s%gx", speed < 0 ? "\u25c0 " : "\u25b6 ", std::fabs(speed));
        speed_label_.set_text(b);
    } else {
        speed_label_.set_text("");
    }
    signal_play.emit();
    play_ = Glib::signal_timeout().connect(
        [this] {
            const Micros t = sound_.clock();
            if (sound_.ended() || !sound_.running()) {
                play_.disconnect();
                sound_.stop();
                glyph::set_button_glyph(*play_btn_, "play");
                speed_label_.set_text("");
                seek(speed_ > 0 ? length() : 0);
                return false;
            }
            if (t != pos_) {
                pos_ = std::clamp<Micros>(t, 0, std::max<Micros>(0, length() - 1));
                render();
            }
            return true;
        },
        unsigned(std::clamp(1000.0 / (fps_ * std::fabs(speed)), 10.0, 40.0)));
}

void SourceMonitor::set_tracks(const Project &p) {
    std::string key;
    for (const Track &t : p.tracks)
        key += std::to_string(t.id) + (t.locked ? "L" : "") + (t.captions ? "C" : "") + t.name + "|";
    if (key == tracks_key_)
        return;
    tracks_key_ = key;
    const std::string v = vtarget_.get_active_id(), a = atarget_.get_active_id();
    vtarget_.remove_all();
    atarget_.remove_all();
    vtarget_.append("0", "None");
    atarget_.append("0", "None");
    std::string first_v, first_a;
    for (const Track &t : p.tracks) {
        if (t.locked || t.captions)
            continue;
        if (t.picture()) {
            vtarget_.append(std::to_string(t.id), t.name);
            if (first_v.empty() && t.kind == TrackKind::Video)
                first_v = std::to_string(t.id);
        } else {
            atarget_.append(std::to_string(t.id), t.name);
            if (first_a.empty())
                first_a = std::to_string(t.id);
        }
    }
    if (v.empty() || !vtarget_.set_active_id(v))
        vtarget_.set_active_id(first_v.empty() ? "0" : first_v);
    if (a.empty() || !atarget_.set_active_id(a))
        atarget_.set_active_id(first_a.empty() ? "0" : first_a);
}

int SourceMonitor::picture_target() const {
    if (media_.type == MediaType::Audio)
        return 0;
    return std::atoi(vtarget_.get_active_id().c_str());
}

int SourceMonitor::sound_target() const {
    if (!media_.has_audio || media_.type == MediaType::Image)
        return 0;
    return std::atoi(atarget_.get_active_id().c_str());
}

bool SourceMonitor::handle_key(GdkEventKey *e) {
    if (!loaded())
        return false;
    const bool ctrl = e->state & GDK_CONTROL_MASK, alt = e->state & GDK_MOD1_MASK;
    if (ctrl || alt)
        return false;
    const bool shift = e->state & GDK_SHIFT_MASK;
    switch (e->keyval) {
    case GDK_KEY_i: case GDK_KEY_I: mark_in(); return true;
    case GDK_KEY_o: case GDK_KEY_O: mark_out(); return true;
    case GDK_KEY_space: toggle_play(); return true;
    case GDK_KEY_j: case GDK_KEY_J: shuttle(-1); return true;
    case GDK_KEY_k: case GDK_KEY_K: shuttle(0); return true;
    case GDK_KEY_l: case GDK_KEY_L: shuttle(1); return true;
    case GDK_KEY_Left: step(shift ? -10 : -1); return true;
    case GDK_KEY_Right: step(shift ? 10 : 1); return true;
    case GDK_KEY_Home: seek(0); return true;
    case GDK_KEY_End: seek(length()); return true;
    case GDK_KEY_comma: signal_edit.emit(false); return true;
    case GDK_KEY_period: signal_edit.emit(true); return true;
    case GDK_KEY_Escape: close(); return true;
    default: return false;
    }
}

bool SourceMonitor::on_frame_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int W = view_.get_allocated_width(), H = view_.get_allocated_height();
    cr->set_source_rgb(0.04, 0.05, 0.06);
    cr->paint();
    if (frame_) {
        const double k = std::min(double(W) / frame_->get_width(), double(H) / frame_->get_height());
        const double w = frame_->get_width() * k, h = frame_->get_height() * k;
        cr->save();
        cr->translate((W - w) / 2, (H - h) / 2);
        cr->scale(k, k);
        Gdk::Cairo::set_source_pixbuf(cr, frame_, 0, 0);
        cr->paint();
        cr->restore();
    } else if (loaded()) {
        // A sound file: its name over a dark field.
        auto layout = view_.create_pango_layout(media_.type == MediaType::Audio ? "\u266a " + media_.name : media_.name);
        int lw, lh;
        layout->get_pixel_size(lw, lh);
        cr->set_source_rgb(0.7, 0.72, 0.76);
        cr->move_to((W - lw) / 2.0, (H - lh) / 2.0);
        layout->show_in_cairo_context(cr);
    } else {
        auto layout = view_.create_pango_layout("Right-click a file in the bin and pick \u201cOpen in Source Monitor\u201d");
        layout->set_width((W - 20) * PANGO_SCALE);
        layout->set_alignment(Pango::ALIGN_CENTER);
        layout->set_wrap(Pango::WRAP_WORD);
        int lw, lh;
        layout->get_pixel_size(lw, lh);
        cr->set_source_rgb(0.64, 0.68, 0.72);  // review-1 V4: the dim text colour
        cr->move_to(10, (H - lh) / 2.0);
        layout->show_in_cairo_context(cr);
    }
    return true;
}

bool SourceMonitor::on_bar_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int W = bar_.get_allocated_width(), H = bar_.get_allocated_height();
    cr->set_source_rgb(0.10, 0.11, 0.13);
    cr->rectangle(0, 4, W, H - 8);
    cr->fill();
    const Micros len = length();
    if (len <= 0)
        return true;
    auto X = [&](Micros t) { return double(W) * double(t) / double(len); };
    // The marked range.
    cr->set_source_rgba(0.30, 0.69, 0.31, in_ >= 0 || out_ >= 0 ? 0.55 : 0.18);
    cr->rectangle(X(in()), 4, std::max(1.0, X(out()) - X(in())), H - 8);
    cr->fill();
    cr->set_source_rgb(0.42, 0.85, 0.45);
    if (in_ >= 0) {
        cr->rectangle(X(in_), 2, 2, H - 4);
        cr->fill();
    }
    if (out_ >= 0) {
        cr->rectangle(X(out_) - 2, 2, 2, H - 4);
        cr->fill();
    }
    cr->set_source_rgb(0.95, 0.35, 0.35);
    cr->rectangle(X(pos_) - 1, 0, 2, H);
    cr->fill();
    return true;
}

void SourceMonitor::bar_seek(double x) {
    const int W = std::max(1, bar_.get_allocated_width());
    if (playing())
        pause();
    seek(Micros(std::clamp(x / W, 0.0, 1.0) * double(length())));
}
