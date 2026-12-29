// SPDX-License-Identifier: GPL-3.0-or-later
#include "colour_panel.hpp"

#include "../engine/conform.hpp"
#include "../engine/grade.hpp"
#include "glyphs.hpp"
#include "theme.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>

using namespace lve;

namespace {

lve::Grade g_clipboard;
bool g_have_clipboard = false;

Gtk::Label *row_label(const std::string &t) {
    auto *l = Gtk::manage(new Gtk::Label(t));
    l->set_xalign(0);
    l->get_style_context()->add_class("dim-label");
    return l;
}

Gtk::Button *ghost(Gtk::Button &b, const std::string &tip) {
    b.get_style_context()->add_class("ghost");
    b.set_relief(Gtk::RELIEF_NONE);
    b.set_tooltip_text(tip);
    return &b;
}

// Combo boxes otherwise keep the width of their longest item, which pushes
// the Colour page past the inspector and clips controls on the right.
void fit_combo(Gtk::ComboBoxText &cb) {
    cb.set_hexpand(true);
    cb.set_halign(Gtk::ALIGN_FILL);
    cb.set_size_request(72, -1);
    for (Gtk::CellRenderer *cell : cb.get_cells())
        if (auto *t = dynamic_cast<Gtk::CellRendererText *>(cell))
            t->property_ellipsize() = Pango::ELLIPSIZE_END;
}

std::string pick_cube(Gtk::Widget &from, const std::string &title, const std::string &current) {
    auto *top = dynamic_cast<Gtk::Window *>(from.get_toplevel());
    Gtk::FileChooserDialog d(title, Gtk::FILE_CHOOSER_ACTION_OPEN);
    if (top)
        d.set_transient_for(*top);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Open", Gtk::RESPONSE_ACCEPT);
    auto f = Gtk::FileFilter::create();
    f->set_name("LUTs (.cube)");
    f->add_pattern("*.cube");
    f->add_pattern("*.CUBE");
    d.add_filter(f);
    if (!current.empty())
        d.set_filename(current);
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return "";
    std::string path = d.get_filename();
    std::string err;
    if (!cached_cube(path, &err)) {
        Gtk::MessageDialog m(d, "This LUT can't be read", false, Gtk::MESSAGE_WARNING);
        m.set_secondary_text(err);
        m.run();
        return "";
    }
    return path;
}

const char *kWheelNames[] = {"Lift", "Gamma", "Gain"};
const char *kWheelTips[] = {"Shadows: drag towards a colour to tint the dark parts",
                            "Midtones: drag towards a colour to tint the middle greys",
                            "Highlights: drag towards a colour to tint the bright parts"};
// Wheel colour at angle a (radians, 0 = right, counter-clockwise): the hue
// the grade pushes towards, matching grade.cpp (x = red-cyan axis rotated).
void hue_rgb(double a, double &r, double &g, double &b) {
    double h = std::fmod(a / (2 * M_PI) + 1.0, 1.0) * 6.0;
    const double x = 1 - std::fabs(std::fmod(h, 2.0) - 1);
    r = g = b = 0;
    switch (int(h)) {
    case 0: r = 1; g = x; break;
    case 1: r = x; g = 1; break;
    case 2: g = 1; b = x; break;
    case 3: g = x; b = 1; break;
    case 4: r = x; b = 1; break;
    default: r = 1; b = x; break;
    }
}

}  // namespace

// ---------------------------------------------------------------- wheel

ColourWheel::ColourWheel() {
    // Three wheels sit in a row. 84 px each made the Colour page wider than
    // the inspector; the wheel draws to whatever size it is given.
    set_size_request(56, 56);
    set_hexpand(true);
    add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
}

void ColourWheel::set_point(double x, double y) {
    x_ = x;
    y_ = y;
    queue_draw();
}

bool ColourWheel::on_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const double w = get_allocated_width(), h = get_allocated_height();
    const double cx = w / 2, cy = h / 2, rad = std::min(w, h) / 2 - 3;
    // Hue ring, fading to grey in the middle.
    const int steps = 72;
    for (int i = 0; i < steps; ++i) {
        const double a0 = 2 * M_PI * i / steps, a1 = 2 * M_PI * (i + 1) / steps + 0.01;
        double r, g, b;
        hue_rgb(a0, r, g, b);
        auto grad = Cairo::RadialGradient::create(cx, cy, 0, cx, cy, rad);
        grad->add_color_stop_rgb(0, 0.32, 0.32, 0.32);
        grad->add_color_stop_rgb(1, 0.25 + 0.55 * r, 0.25 + 0.55 * g, 0.25 + 0.55 * b);
        cr->move_to(cx, cy);
        cr->arc_negative(cx, cy, rad, -a0, -a1);
        cr->close_path();
        cr->set_source(grad);
        cr->fill();
    }
    cr->set_source_rgba(0, 0, 0, 0.5);
    cr->set_line_width(1);
    cr->arc(cx, cy, rad, 0, 2 * M_PI);
    cr->stroke();
    cr->move_to(cx - 4, cy);
    cr->line_to(cx + 4, cy);
    cr->move_to(cx, cy - 4);
    cr->line_to(cx, cy + 4);
    cr->set_source_rgba(1, 1, 1, 0.35);
    cr->stroke();
    const double px = cx + x_ * rad, py = cy - y_ * rad;
    cr->arc(px, py, 5, 0, 2 * M_PI);
    cr->set_source_rgb(1, 1, 1);
    cr->fill_preserve();
    cr->set_source_rgb(0.1, 0.1, 0.1);
    cr->set_line_width(1.5);
    cr->stroke();
    return true;
}

void ColourWheel::move_to(double px, double py, bool fine) {
    const double w = get_allocated_width(), h = get_allocated_height();
    const double rad = std::min(w, h) / 2 - 3;
    const double k = fine ? 0.1 : 0.5;
    double x = start_x_ + (px - press_x_) / rad * k, y = start_y_ - (py - press_y_) / rad * k;
    const double d = std::hypot(x, y);
    if (d > 1) {
        x /= d;
        y /= d;
    }
    set_point(x, y);
    signal_moved.emit();
}

bool ColourWheel::on_button_press_event(GdkEventButton *e) {
    if (e->button != 1)
        return false;
    if (e->type == GDK_2BUTTON_PRESS) {
        dragging_ = false;
        signal_begin.emit();
        set_point(0, 0);
        signal_moved.emit();
        signal_end.emit();
        return true;
    }
    if (e->type != GDK_BUTTON_PRESS)
        return true;
    dragging_ = true;
    press_x_ = e->x;
    press_y_ = e->y;
    start_x_ = x_;
    start_y_ = y_;
    signal_begin.emit();
    return true;
}

bool ColourWheel::on_motion_notify_event(GdkEventMotion *e) {
    if (dragging_)
        move_to(e->x, e->y, (e->state & GDK_SHIFT_MASK) != 0);
    return true;
}

bool ColourWheel::on_button_release_event(GdkEventButton *) {
    if (dragging_) {
        dragging_ = false;
        signal_end.emit();
    }
    return true;
}

// ---------------------------------------------------------------- curves

CurveEditor::CurveEditor() {
    set_size_request(-1, 170);
    add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
    set_tooltip_text("Click to add a point, drag to move it, double-click a point to remove it");
}

void CurveEditor::set_points(const std::vector<std::pair<double, double>> &pts, int channel) {
    if (drag_ >= 0)
        return;  // the drag owns them
    pts_ = pts;
    channel_ = channel;
    queue_draw();
}

void CurveEditor::to_unit(double px, double py, double &x, double &y) const {
    const double w = get_allocated_width() - 12, h = get_allocated_height() - 12;
    x = std::clamp((px - 6) / w, 0.0, 1.0);
    y = std::clamp(1 - (py - 6) / h, 0.0, 1.0);
}

bool CurveEditor::on_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const double W = get_allocated_width(), H = get_allocated_height();
    const double w = W - 12, h = H - 12;
    theme::rounded_rect(cr, 0, 0, W, H, 6);
    cr->set_source_rgb(0.09, 0.10, 0.12);
    cr->fill();
    cr->set_line_width(1);
    cr->set_source_rgba(1, 1, 1, 0.08);
    for (int i = 1; i < 4; ++i) {
        cr->move_to(6 + w * i / 4, 6);
        cr->line_to(6 + w * i / 4, 6 + h);
        cr->move_to(6, 6 + h * i / 4);
        cr->line_to(6 + w, 6 + h * i / 4);
    }
    cr->stroke();
    cr->move_to(6, 6 + h);
    cr->line_to(6 + w, 6);
    cr->set_source_rgba(1, 1, 1, 0.15);
    cr->stroke();
    const double col[4][3] = {{0.92, 0.92, 0.92}, {1, 0.36, 0.31}, {0.30, 0.85, 0.35}, {0.35, 0.62, 1}};
    for (int i = 0; i <= int(w); ++i) {
        const double x = i / w;
        const double y = std::clamp(curve_eval(pts_, x), 0.0, 1.0);
        if (i == 0)
            cr->move_to(6 + i, 6 + h * (1 - y));
        else
            cr->line_to(6 + i, 6 + h * (1 - y));
    }
    cr->set_source_rgb(col[channel_][0], col[channel_][1], col[channel_][2]);
    cr->set_line_width(2);
    cr->stroke();
    for (const auto &p : pts_) {
        cr->arc(6 + p.first * w, 6 + (1 - p.second) * h, 4.5, 0, 2 * M_PI);
        cr->set_source_rgb(col[channel_][0], col[channel_][1], col[channel_][2]);
        cr->fill_preserve();
        cr->set_source_rgb(0.05, 0.05, 0.05);
        cr->set_line_width(1);
        cr->stroke();
    }
    return true;
}

bool CurveEditor::on_button_press_event(GdkEventButton *e) {
    if (e->button != 1)
        return false;
    const double w = get_allocated_width() - 12, h = get_allocated_height() - 12;
    int hit = -1;
    for (std::size_t i = 0; i < pts_.size(); ++i)
        if (std::hypot(6 + pts_[i].first * w - e->x, 6 + (1 - pts_[i].second) * h - e->y) < 8)
            hit = int(i);
    if (e->type == GDK_2BUTTON_PRESS) {
        if (hit >= 0) {
            signal_begin.emit();
            pts_.erase(pts_.begin() + hit);
            signal_moved.emit();
            signal_end.emit();
            drag_ = -1;
            queue_draw();
        }
        return true;
    }
    if (e->type != GDK_BUTTON_PRESS)
        return true;
    signal_begin.emit();
    if (hit < 0) {
        double x, y;
        to_unit(e->x, e->y, x, y);
        pts_.emplace_back(x, y);
        std::sort(pts_.begin(), pts_.end());
        for (std::size_t i = 0; i < pts_.size(); ++i)
            if (pts_[i].first == x && pts_[i].second == y)
                hit = int(i);
        signal_moved.emit();
    }
    drag_ = hit;
    queue_draw();
    return true;
}

bool CurveEditor::on_motion_notify_event(GdkEventMotion *e) {
    if (drag_ < 0)
        return true;
    double x, y;
    to_unit(e->x, e->y, x, y);
    // Keep the order: a point stays between its neighbours.
    const double lo = drag_ > 0 ? pts_[drag_ - 1].first + 0.01 : 0.0;
    const double hi = drag_ + 1 < int(pts_.size()) ? pts_[drag_ + 1].first - 0.01 : 1.0;
    pts_[drag_] = {std::clamp(x, lo, std::max(lo, hi)), y};
    queue_draw();
    signal_moved.emit();
    return true;
}

bool CurveEditor::on_button_release_event(GdkEventButton *) {
    if (drag_ >= 0) {
        drag_ = -1;
        signal_end.emit();
    }
    return true;
}

// ---------------------------------------------------------------- panel

ColourPanel::ColourPanel(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 10), editor_(editor) {
    set_hexpand(true);
    set_border_width(6);
    empty_.set_text("Select a video, picture or adjustment-layer clip to grade it.");
    empty_.set_line_wrap(true);
    empty_.set_max_width_chars(16);
    empty_.get_style_context()->add_class("dim-label");
    empty_.set_margin_top(24);
    pack_start(empty_, Gtk::PACK_SHRINK);

    // Title row with copy / paste / reset.
    auto *head = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    title_.set_xalign(0);
    title_.set_ellipsize(Pango::ELLIPSIZE_END);
    title_.get_style_context()->add_class("h2");
    head->pack_start(title_, Gtk::PACK_EXPAND_WIDGET);
    auto *copy = Gtk::manage(new Gtk::Button("Copy"));
    auto *paste = Gtk::manage(new Gtk::Button("Paste"));
    auto *reset = Gtk::manage(new Gtk::Button("Reset"));
    ghost(*copy, "Copy this clip's grade and LUT (Ctrl+Alt+C)");
    ghost(*paste, "Paste the copied grade and LUT onto the selected clips (Ctrl+Alt+V)");
    ghost(*reset, "Take the grade and LUT off this clip");
    copy->signal_clicked().connect([this] { copy_grade(); });
    paste->signal_clicked().connect([this] { paste_grade(); });
    reset->signal_clicked().connect([this] { reset_grade(); });
    body_.pack_start(*head, Gtk::PACK_SHRINK);
    auto *tools = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    tools->set_homogeneous(true);
    for (Gtk::Button *b : {copy, paste, reset}) {
        b->set_hexpand(true);
        tools->pack_start(*b, Gtk::PACK_EXPAND_WIDGET);
    }
    body_.pack_start(*tools, Gtk::PACK_SHRINK);

    // FW2: interpret footage.
    {
        auto &b = interp_card_.body();
        auto *g = Gtk::manage(new Gtk::Grid());
        g->set_row_spacing(6);
        g->set_column_spacing(8);
        space_.append("0", "From the file");
        space_.append("1", "BT.709 (HD)");
        space_.append("2", "BT.601 (SD)");
        space_.append("3", "BT.2020");
        space_.append("4", "BT.2020 PQ");
        space_.append("5", "BT.2020 HLG");
        range_.append("0", "From the file");
        range_.append("1", "Limited (16\u2013235)");
        range_.append("2", "Full (0\u2013255)");
        field_.append("0", "From the file");
        field_.append("1", "Progressive");
        field_.append("2", "Interlaced, top first");
        field_.append("3", "Interlaced, bottom first");
        field_.append("4", "Telecined 3:2");
        motion_.append("0", "Nearest frame");
        motion_.append("1", "Blend frames");
        motion_.append("2", "Optical flow");
        motion_.set_tooltip_text("When the clip's frame rate is not the film's: repeat or drop frames, blend "
                                 "neighbouring frames, or make new ones from the motion (slow; rendered once)");
        detect_.set_tooltip_text("Look at the picture to tell progressive, interlaced and telecined footage apart");
        space_.set_tooltip_text("The colours the file was made in. Change it when the file says the wrong thing.");
        range_.set_tooltip_text("Washed-out or crushed blacks usually mean the range is read wrong.");
        field_.set_tooltip_text("Interlaced footage is deinterlaced when it plays and exports.");
        for (Gtk::ComboBoxText *cb : {&space_, &range_, &field_, &motion_})
            fit_combo(*cb);
        auto *rbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
        auto *rrow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
        auto adj = Gtk::Adjustment::create(24, 1, 240, 0.001, 1, 0);
        rate_ = Gtk::manage(new Gtk::SpinButton(adj, 1, 3));
        rate_->set_numeric(true);
        rate_->set_width_chars(6);
        rate_->set_hexpand(true);
        rate_->set_max_width_chars(7);
        rrow->pack_start(*rate_, Gtk::PACK_EXPAND_WIDGET);
        rrow->pack_start(*Gtk::manage(new Gtk::Label("fps")), Gtk::PACK_SHRINK);
        rbox->pack_start(*row_label("Frame rate"), Gtk::PACK_SHRINK);
        rbox->pack_start(rate_on_, Gtk::PACK_SHRINK);
        rbox->pack_start(*rrow, Gtk::PACK_SHRINK);
        rate_on_.set_tooltip_text("Play every frame at this rate: 60 fps footage at 24 plays in smooth slow motion");
        auto *frow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
        field_.set_hexpand(true);
        detect_.set_halign(Gtk::ALIGN_START);
        frow->set_hexpand(true);
        frow->pack_start(field_, Gtk::PACK_EXPAND_WIDGET);
        frow->pack_start(detect_, Gtk::PACK_SHRINK);
        g->set_hexpand(true);
        g->set_column_spacing(8);
        int row = 0;
        for (auto pr : {std::pair<const char *, Gtk::Widget *>{"Colours", &space_}, {"Range", &range_},
                        {"Fields", frow}, {"Rate mismatch", &motion_}}) {
            g->attach(*row_label(pr.first), 0, row);
            pr.second->set_hexpand(true);
            pr.second->set_halign(Gtk::ALIGN_FILL);
            g->attach(*pr.second, 1, row++, 1, 1);
        }
        rbox->set_hexpand(true);
        g->attach(*rbox, 0, row, 2, 1);
        b.pack_start(*g, Gtk::PACK_SHRINK);
        interp_note_.set_xalign(0);
        interp_note_.set_line_wrap(true);
        interp_note_.set_max_width_chars(16);
        interp_note_.get_style_context()->add_class("dim-label");
        b.pack_start(interp_note_, Gtk::PACK_SHRINK);
        flow_bar_.set_valign(Gtk::ALIGN_CENTER);
        flow_bar_.set_hexpand(true);
        flow_row_.pack_start(flow_btn_, Gtk::PACK_SHRINK);
        flow_row_.pack_start(flow_bar_, Gtk::PACK_EXPAND_WIDGET);
        b.pack_start(flow_row_, Gtk::PACK_SHRINK);
        flow_note_.set_xalign(0);
        flow_note_.set_line_wrap(true);
        flow_note_.set_max_width_chars(16);
        flow_note_.get_style_context()->add_class("dim-label");
        b.pack_start(flow_note_, Gtk::PACK_SHRINK);
        detect_.signal_clicked().connect([this] { start_job(true); });
        flow_btn_.signal_clicked().connect([this] { start_job(false); });
        auto set_int = [this](Gtk::ComboBoxText &cb, const char *label, int Interpret::*field) {
            cb.signal_changed().connect([this, &cb, label, field] {
                const int v = std::atoi(cb.get_active_id().c_str());
                interp_change(label, [v, field](Project &, Clip &c) {
                    if (c.interp.*field == v)
                        return false;
                    c.interp.*field = v;
                    return true;
                });
            });
        };
        set_int(space_, "Interpret colours", &Interpret::space);
        set_int(range_, "Interpret range", &Interpret::range);
        set_int(field_, "Interpret fields", &Interpret::field);
        set_int(motion_, "Frame-rate conform", &Interpret::motion);
        auto rate_changed = [this] {
            const double fps = rate_on_.get_active() ? rate_->get_value() : 0.0;
            rate_->set_sensitive(rate_on_.get_active());
            interp_change("Interpret frame rate", [fps](Project &p, Clip &c) {
                const MediaItem *m = p.media_item(c.path);
                if (!m || m->fps <= 0 || std::fabs(c.interp.fps - fps) < 1e-9)
                    return false;
                return p.interpret_rate(c.id, fps, m->fps);
            });
        };
        rate_on_.signal_toggled().connect(rate_changed);
        rate_->signal_value_changed().connect(rate_changed);
        body_.pack_start(interp_card_, Gtk::PACK_SHRINK);
    }

    // PW1: LUTs.
    {
        auto &b = lut_card_.body();
        auto lut_row = [this, &b](const char *label, Gtk::Label &name, Gtk::Button &clear, const char *tip,
                                  bool track) {
            b.pack_start(*row_label(label), Gtk::PACK_SHRINK);
            auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
            auto *choose = Gtk::manage(new Gtk::Button("Choose\u2026"));
            choose->set_tooltip_text(tip);
            name.set_xalign(0);
            name.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
            row->pack_start(name, Gtk::PACK_EXPAND_WIDGET);
            row->pack_end(*ghost(clear, "No LUT"), Gtk::PACK_SHRINK);
            row->pack_end(*choose, Gtk::PACK_SHRINK);
            b.pack_start(*row, Gtk::PACK_SHRINK);
            choose->signal_clicked().connect([this, track, choose] {
                const Clip *c = editor_.project.clip(editor_.selected());
                if (!c)
                    return;
                const Track *t = editor_.project.track_of(c->id);
                const std::string path = pick_cube(*choose, track ? "Track LUT" : "Clip LUT",
                                                   track ? t->lut : c->grade.lut);
                if (path.empty())
                    return;
                if (track) {
                    const int tid = t->id;
                    editor_.edit("Track LUT", [tid, path](Project &p) {
                        Track *tr = p.track(tid);
                        if (!tr || tr->locked || tr->lut == path)
                            return false;
                        tr->lut = path;
                        p.touch();
                        return true;
                    });
                } else {
                    grade_change("Clip LUT", [path](Grade &g) { g.lut = path; });
                }
            });
            clear.signal_clicked().connect([this, track] {
                if (track) {
                    const Track *t = editor_.project.track_of(editor_.selected());
                    if (!t)
                        return;
                    const int tid = t->id;
                    editor_.edit("No track LUT", [tid](Project &p) {
                        Track *tr = p.track(tid);
                        if (!tr || tr->locked || tr->lut.empty())
                            return false;
                        tr->lut.clear();
                        p.touch();
                        return true;
                    });
                } else {
                    grade_change("No clip LUT", [](Grade &g) { g.lut.clear(); });
                }
            });
        };
        lut_row("This clip", lut_name_, lut_clear_, "Apply a .cube LUT to this clip, before its grade", false);
        lut_mix_.add_mark(100);
        b.pack_start(lut_mix_, Gtk::PACK_SHRINK);
        lut_row("Every clip on this track", track_lut_name_, track_lut_clear_,
                "Apply a .cube LUT to every clip on this track, after each clip's grade", true);
        auto *lut_note = dim_text("The output LUT for the whole film is in Project Settings.", true);
        lut_note->set_max_width_chars(16);
        b.pack_start(*lut_note, Gtk::PACK_SHRINK);
        body_.pack_start(lut_card_, Gtk::PACK_SHRINK);
        lut_mix_.adjustment()->signal_value_changed().connect([this] {
            const double v = lut_mix_.value() / 100.0;
            grade_change("LUT mix", [v](Grade &g) { g.lut_mix = v; });
        });
        lut_mix_.scale().signal_button_press_event().connect([this](GdkEventButton *) { begin("LUT mix"); return false; }, false);
        lut_mix_.scale().signal_button_release_event().connect([this](GdkEventButton *) { end(); return false; }, false);
    }

    // PW2: the grade.
    {
        auto &b = grade_card_.body();
        grade_eye_ = grade_card_.add_eye("Turn the grade and LUT on or off");
        grade_eye_->signal_toggled().connect([this] {
            const bool on = grade_eye_->get_active();
            grade_change(on ? "Grade on" : "Grade off", [on](Grade &g) { g.enabled = on; });
        });
        auto *wrow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
        wrow->set_homogeneous(true);
        for (int i = 0; i < 3; ++i) {
            auto *col = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 2));
            auto *l = Gtk::manage(new Gtk::Label(kWheelNames[i]));
            l->get_style_context()->add_class("dim-label");
            col->pack_start(*l, Gtk::PACK_SHRINK);
            wheels_[i].set_tooltip_text(std::string(kWheelTips[i]) + ". Shift-drag for fine moves; double-click to reset.");
            col->pack_start(wheels_[i], Gtk::PACK_EXPAND_WIDGET);
            wrow->pack_start(*col, Gtk::PACK_EXPAND_WIDGET);
            const std::string name = kWheelNames[i];
            wheels_[i].signal_begin.connect([this, name] { begin(name + " colour"); });
            wheels_[i].signal_end.connect([this] { end(); });
            wheels_[i].signal_moved.connect([this, i, name] {
                const double x = wheels_[i].x(), y = wheels_[i].y();
                grade_change(name + " colour", [i, x, y](Grade &g) {
                    double *w = i == 0 ? g.lift : i == 1 ? g.gamma : g.gain;
                    w[0] = x;
                    w[1] = y;
                });
            });
        }
        b.pack_start(*wrow, Gtk::PACK_SHRINK);
        const double lim[3] = {50, 100, 100};
        for (int i = 0; i < 3; ++i) {
            masters_[i] = Gtk::manage(new NumberSlider(kWheelNames[i], -lim[i], lim[i], 1, 0));
            masters_[i]->add_mark(0);
            masters_[i]->set_tooltip_text(std::string(kWheelNames[i]) + " brightness");
            b.pack_start(*masters_[i], Gtk::PACK_SHRINK);
        }
        auto bind = [this](NumberSlider &s, const std::string &label, const std::function<void(Grade &, double)> &set) {
            s.scale().signal_button_press_event().connect([this, label](GdkEventButton *) { begin(label); return false; }, false);
            s.scale().signal_button_release_event().connect([this](GdkEventButton *) { end(); return false; }, false);
            s.adjustment()->signal_value_changed().connect([this, &s, label, set] {
                const double v = s.value();
                grade_change(label, [set, v](Grade &g) { set(g, v); });
            });
        };
        bind(*masters_[0], "Lift", [](Grade &g, double v) { g.lift[3] = v / 100; });
        bind(*masters_[1], "Gamma", [](Grade &g, double v) { g.gamma[3] = v / 100; });
        bind(*masters_[2], "Gain", [](Grade &g, double v) { g.gain[3] = v / 100; });
        for (NumberSlider *s : {&temp_, &tint_})
            s->add_mark(0);
        for (NumberSlider *s : {&contrast_, &sat_})
            s->add_mark(100);
        pivot_.add_mark(43.5);
        bind(temp_, "Temperature", [](Grade &g, double v) { g.temperature = v; });
        bind(tint_, "Tint", [](Grade &g, double v) { g.tint = v; });
        bind(contrast_, "Contrast", [](Grade &g, double v) { g.contrast = v / 100; });
        bind(pivot_, "Pivot", [](Grade &g, double v) { g.pivot = v / 100; });
        bind(sat_, "Saturation", [](Grade &g, double v) { g.saturation = v / 100; });
        temp_.set_tooltip_text("Warmer (orange) or cooler (blue)");
        tint_.set_tooltip_text("Towards magenta or green");
        pivot_.set_tooltip_text("The brightness contrast turns around");
        for (NumberSlider *s : {&temp_, &tint_, &contrast_, &pivot_, &sat_})
            b.pack_start(*s, Gtk::PACK_SHRINK);

        b.pack_start(*cap_label("CURVES"), Gtk::PACK_SHRINK);
        curve_ch_.add_item("0", "Master", "Brightness of all three colours");
        curve_ch_.add_item("1", "Red");
        curve_ch_.add_item("2", "Green");
        curve_ch_.add_item("3", "Blue");
        // Four default-padded segments were wider than the inspector. Keep
        // the names readable and let the row shrink with the card.
        curve_ch_.set_hexpand(true);
        curve_ch_.get_style_context()->add_class("curve-ch");
        curve_ch_.set_active("0");
        curve_ch_.signal_changed.connect([this](const std::string &id) {
            channel_ = std::atoi(id.c_str());
            sync();
        });
        b.pack_start(curve_ch_, Gtk::PACK_SHRINK);
        b.pack_start(curve_, Gtk::PACK_SHRINK);
        curve_.signal_begin.connect([this] { begin("Curve"); });
        curve_.signal_end.connect([this] { end(); });
        curve_.signal_moved.connect([this] {
            auto pts = curve_.points();
            const int ch = channel_;
            grade_change("Curve", [pts, ch](Grade &g) { g.curves[ch] = pts; });
        });
        grade_note_.set_xalign(0);
        grade_note_.set_line_wrap(true);
        grade_note_.set_max_width_chars(16);
        grade_note_.get_style_context()->add_class("dim-label");
        b.pack_start(grade_note_, Gtk::PACK_SHRINK);
        body_.pack_start(grade_card_, Gtk::PACK_SHRINK);
    }
    body_.set_hexpand(true);
    pack_start(body_, Gtk::PACK_SHRINK);

    editor_.signal_selection.connect([this] { sync(); });
    editor_.signal_changed.connect([this] { sync(); });
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&empty_, &body_, &interp_card_}) {
        w->show_all();
        w->set_no_show_all(true);
    }
    sync();
}

void ColourPanel::begin(const std::string &label) {
    if (editor_.selected() && !editor_.dragging())
        editor_.begin_drag(label);
}

void ColourPanel::end() {
    const bool cancelled = editor_.drag_cancelled();
    if (editor_.dragging() || cancelled)
        editor_.end_drag();
    if (cancelled)
        sync();
}

void ColourPanel::grade_change(const std::string &label, const std::function<void(Grade &)> &fn) {
    if (syncing_)
        return;
    const int id = editor_.selected();
    if (!id)
        return;
    auto apply = [id, fn](Project &p) {
        Clip *c = p.clip(id);
        if (!c || !p.editable(id))
            return false;
        Grade g = c->grade;
        fn(g);
        if (g == c->grade)
            return false;
        c->grade = g;
        p.touch();
        return true;
    };
    if (editor_.dragging())
        editor_.drag(apply);
    else
        editor_.edit(label, apply, label + "#" + std::to_string(id));
}

void ColourPanel::interp_change(const std::string &label, const std::function<bool(Project &, Clip &)> &fn) {
    if (syncing_)
        return;
    const int id = editor_.selected();
    editor_.edit(label, [id, fn](Project &p) {
        Clip *c = p.clip(id);
        if (!c || !p.editable(id) || c->kind != ClipKind::Media)
            return false;
        if (!fn(p, *c))
            return false;
        p.touch();
        return true;
    });
}

bool ColourPanel::has_copied_grade() { return g_have_clipboard; }

void ColourPanel::copy_grade() {
    const Clip *c = editor_.project.clip(editor_.selected());
    if (!c)
        return;
    g_clipboard = c->grade;
    g_have_clipboard = true;
}

void ColourPanel::paste_grade() {
    if (!g_have_clipboard)
        return;
    const std::vector<int> ids = editor_.selection();
    const Grade g = g_clipboard;
    editor_.edit("Paste grade", [ids, g](Project &p) {
        bool any = false;
        for (int id : ids) {
            Clip *c = p.clip(id);
            const Track *t = p.track_of(id);
            if (!c || !p.editable(id) || !t->picture() || c->kind == ClipKind::Text || c->grade == g)
                continue;
            c->grade = g;
            any = true;
        }
        if (any)
            p.touch();
        return any;
    });
}

void ColourPanel::reset_grade() {
    const std::vector<int> ids = editor_.selection();
    editor_.edit("Reset grade", [ids](Project &p) {
        bool any = false;
        for (int id : ids) {
            Clip *c = p.clip(id);
            if (!c || !p.editable(id) || c->grade == Grade())
                continue;
            c->grade = Grade();
            any = true;
        }
        if (any)
            p.touch();
        return any;
    });
}

void ColourPanel::sync() {
    syncing_ = true;
    const Project &p = editor_.project;
    const Clip *c = p.clip(editor_.selected());
    const Track *t = c ? p.track_of(c->id) : nullptr;
    const bool ok = c && t->picture() && c->kind != ClipKind::Text;
    empty_.set_visible(!ok);
    body_.set_visible(ok);
    if (ok) {
        const bool locked = t->locked;
        body_.set_sensitive(!locked);
        title_.set_text(c->kind == ClipKind::Adjust ? "Adjustment layer" : c->name);
        const bool media = c->kind == ClipKind::Media;
        interp_card_.set_visible(media);
        if (media) {
            space_.set_active_id(std::to_string(c->interp.space));
            range_.set_active_id(std::to_string(c->interp.range));
            field_.set_active_id(std::to_string(c->interp.field));
            const MediaItem *m = p.media_item(c->path);
            rate_on_.set_active(c->interp.fps > 0);
            rate_->set_sensitive(c->interp.fps > 0);
            rate_->set_value(c->interp.fps > 0 ? c->interp.fps : m && m->fps > 0 ? m->fps : 24);
            std::string note;
            if (m && m->fps > 0)
                note = "The file runs at " + Glib::ustring::format(std::fixed, std::setprecision(3), m->fps) + " fps.";
            if (c->interp.fps > 0 && m && m->fps > 0)
                note += " Playing at " + Glib::ustring::format(std::fixed, std::setprecision(0), 100.0 * c->interp.fps / m->fps) +
                        " % speed, frame for frame.";
            motion_.set_active_id(std::to_string(c->interp.motion));
            // FW11: what the clip needs and what the film is.
            auto oi = orders_.find(c->path);
            if (oi == orders_.end()) {
                int o = 0;
                try {
                    o = VideoSource(c->path).field_order();
                } catch (const std::exception &) {
                }
                oi = orders_.emplace(c->path, o).first;
            }
            const int order = oi->second;
            double sfps = m ? m->fps : 0;
            const ConformPlan plan = conform_plan(*c, order, sfps, p.fps());
            const double need = p.fps() * c->speed;
            if (sfps > 0 && std::fabs(sfps * (c->interp.field == 4 ? 0.8 : 1.0) - need) / need > 0.002 && c->hold == 0)
                note += std::string(note.empty() ? "" : "\n") + "The film needs " +
                        Glib::ustring::format(std::fixed, std::setprecision(3), need) +
                        " source frames a second: frames are " +
                        (c->interp.motion == 1 ? "blended." : c->interp.motion == 2 ? "made from the motion." : "repeated or dropped.");
            auto det = detected_.find(c->path);
            if (det != detected_.end())
                note += std::string(note.empty() ? "" : "\n") + "Detected: " + scan_name(det->second) + ".";
            interp_note_.set_text(note);
            interp_note_.set_visible(!note.empty());
            const bool busy = job_.joinable();
            detect_.set_sensitive(!busy);
            const bool flow = c->interp.motion == 2 && !plan.cache.empty();
            const bool ready = flow && Glib::file_test(plan.cache, Glib::FILE_TEST_EXISTS);
            flow_row_.set_visible(flow && (!ready || (busy && !job_detect_)));
            flow_btn_.set_sensitive(!busy);
            flow_note_.set_visible(flow);
            flow_note_.set_text(ready ? "Optical flow is rendered and used in the preview and export."
                                : busy && !job_detect_ ? "Rendering\u2026 the preview blends frames until it is done."
                                : !job_error_.empty() ? "Optical flow failed: " + job_error_
                                : "The preview blends frames until this is rendered. Export renders it first.");
        }
        const Grade &g = c->grade;
        lut_name_.set_text(g.lut.empty() ? "None" : Glib::path_get_basename(g.lut));
        lut_name_.set_tooltip_text(g.lut);
        lut_clear_.set_sensitive(!g.lut.empty());
        lut_mix_.set_value(g.lut_mix * 100);
        lut_mix_.set_sensitive(!g.lut.empty());
        track_lut_name_.set_text(t->lut.empty() ? "None" : Glib::path_get_basename(t->lut));
        track_lut_name_.set_tooltip_text(t->lut);
        track_lut_clear_.set_sensitive(!t->lut.empty());
        if (!g.lut.empty() && !Glib::file_test(g.lut, Glib::FILE_TEST_EXISTS))
            lut_name_.set_text("Missing: " + Glib::path_get_basename(g.lut));
        grade_eye_->set_active(g.enabled);
        const double *w[3] = {g.lift, g.gamma, g.gain};
        for (int i = 0; i < 3; ++i) {
            wheels_[i].set_point(w[i][0], w[i][1]);
            masters_[i]->set_value(w[i][3] * 100);
        }
        temp_.set_value(g.temperature);
        tint_.set_value(g.tint);
        contrast_.set_value(g.contrast * 100);
        pivot_.set_value(g.pivot * 100);
        sat_.set_value(g.saturation * 100);
        curve_.set_points(g.curves[channel_], channel_);
        grade_note_.set_text(c->kind == ClipKind::Adjust
                                 ? "This layer grades everything under it while it lasts."
                                 : g.enabled ? "" : "The grade is off: the clip shows as shot.");
        grade_note_.set_visible(!grade_note_.get_text().empty());
    }
    syncing_ = false;
}

ColourPanel::~ColourPanel() {
    // The poll timer captures this: it must not fire on a freed panel
    // (review-1 B8). The scan stops early too, so closing doesn't wait.
    job_poll_.disconnect();
    job_stop_ = true;
    if (job_.joinable())
        job_.join();
}

void ColourPanel::start_job(bool detect) {
    if (job_.joinable())
        return;
    const Clip *c = editor_.project.clip(editor_.selected());
    if (!c || c->kind != ClipKind::Media)
        return;
    job_detect_ = detect;
    job_clip_ = c->id;
    job_path_ = c->path;
    job_error_.clear();
    job_stop_ = false;
    job_done_ = false;
    job_progress_ = 0;
    if (detect) {
        detect_.set_label("Looking\u2026");
        job_ = std::thread([this] {
            job_field_ = detect_scan(job_path_, 240, &job_stop_).field;
            job_done_ = true;
        });
    } else {
        int order = 0;
        double fps = 0;
        try {
            VideoSource probe(c->path);
            order = probe.field_order();
            const AVRational fr = probe.frame_rate();
            fps = fr.num > 0 ? av_q2d(fr) : 0;
        } catch (const std::exception &e) {
            job_error_ = e.what();
            sync();
            return;
        }
        const ConformPlan plan = conform_plan(*c, order, fps, editor_.project.fps());
        job_ = std::thread([this, plan] {
            std::string err;
            if (!render_conform_cache(job_path_, plan, [this](double f) { job_progress_ = f; }, &job_stop_, &err))
                job_error_ = err;
            job_done_ = true;
        });
    }
    job_poll_.disconnect();
    job_poll_ = Glib::signal_timeout().connect([this] { return poll_job(); }, 200);
    sync();
}

bool ColourPanel::poll_job() {
    flow_bar_.set_fraction(job_progress_.load());
    if (!job_done_)
        return true;
    job_.join();
    if (job_detect_) {
        detect_.set_label("Detect");
        detected_[job_path_] = job_field_;
        const int id = job_clip_, field = job_field_;
        if (field > 0)
            editor_.edit("Interpret fields", [id, field](Project &p) {
                Clip *c = p.clip(id);
                if (!c || !p.editable(id) || c->interp.field == field)
                    return false;
                c->interp.field = field;
                p.touch();
                return true;
            });
    } else {
        editor_.notify_media_reload(job_path_);  // reopen the decoders: the render is ready
    }
    sync();
    return false;
}
