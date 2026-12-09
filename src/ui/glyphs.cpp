// SPDX-License-Identifier: GPL-3.0-or-later
#include "glyphs.hpp"

#include <cmath>
#include <set>

namespace glyph {

namespace {

using Ctx = Cairo::RefPtr<Cairo::Context>;

void rr(const Ctx &cr, double x, double y, double w, double h, double r) {
    r = std::min({r, w / 2, h / 2});
    cr->begin_new_sub_path();
    cr->arc(x + w - r, y + r, r, -M_PI / 2, 0);
    cr->arc(x + w - r, y + h - r, r, 0, M_PI / 2);
    cr->arc(x + r, y + h - r, r, M_PI / 2, M_PI);
    cr->arc(x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cr->close_path();
}
void ln(const Ctx &cr, double x0, double y0, double x1, double y1) {
    cr->move_to(x0, y0);
    cr->line_to(x1, y1);
    cr->stroke();
}
void circle(const Ctx &cr, double x, double y, double r, bool fill) {
    cr->begin_new_sub_path();
    cr->arc(x, y, r, 0, 2 * M_PI);
    if (fill)
        cr->fill();
    else
        cr->stroke();
}
void speaker_body(const Ctx &cr) {
    cr->move_to(2, 6);
    cr->line_to(5, 6);
    cr->line_to(8.5, 3);
    cr->line_to(8.5, 13);
    cr->line_to(5, 10);
    cr->line_to(2, 10);
    cr->close_path();
    cr->fill();
}
void eye_shape(const Ctx &cr) {
    cr->move_to(1.5, 8);
    cr->curve_to(4, 3.5, 12, 3.5, 14.5, 8);
    cr->curve_to(12, 12.5, 4, 12.5, 1.5, 8);
    cr->stroke();
}

const std::set<std::string> kNames = {
    "play", "pause", "prev", "next", "stepb", "stepf", "new", "open", "save", "undo", "redo", "import", "title",
    "plus", "minus", "x", "eye", "eyeoff", "speaker", "mute", "solo", "lock", "unlock", "select", "razor", "trim", "magnet",
    "link", "unlink", "ripple", "search", "fullscreen", "fit", "film", "music", "image", "chev", "chevr", "check",
    "sparkle", "folder", "export", "marker", "trash", "help", "keyboard", "transition", "copy", "split", "gear",
    "compare", "zoomin", "zoomout"};

}  // namespace

bool known(const std::string &name) { return kNames.count(name) > 0; }

void draw(const Ctx &cr, const std::string &n, double s) {
    cr->save();
    const double u = s / 16.0;
    cr->scale(u, u);
    cr->set_line_width(1.5);
    cr->set_line_cap(Cairo::LINE_CAP_ROUND);
    cr->set_line_join(Cairo::LINE_JOIN_ROUND);
    auto mirror = [&] {
        cr->translate(16, 0);
        cr->scale(-1, 1);
    };
    if (n == "play") {
        cr->move_to(4.5, 2.5);
        cr->line_to(13, 8);
        cr->line_to(4.5, 13.5);
        cr->close_path();
        cr->fill();
    } else if (n == "pause") {
        rr(cr, 3.5, 2.5, 3, 11, 1);
        cr->fill();
        rr(cr, 9.5, 2.5, 3, 11, 1);
        cr->fill();
    } else if (n == "prev" || n == "next") {
        if (n == "next")
            mirror();
        cr->rectangle(2.5, 3, 1.8, 10);
        cr->fill();
        cr->move_to(13, 3);
        cr->line_to(5.5, 8);
        cr->line_to(13, 13);
        cr->close_path();
        cr->fill();
    } else if (n == "stepb" || n == "stepf") {
        if (n == "stepf")
            mirror();
        cr->move_to(11, 3.5);
        cr->line_to(4.5, 8);
        cr->line_to(11, 12.5);
        cr->close_path();
        cr->fill();
        cr->rectangle(12, 3.5, 1.6, 9);
        cr->fill();
    } else if (n == "new") {
        cr->move_to(4, 2);
        cr->line_to(9.5, 2);
        cr->line_to(12.5, 5);
        cr->line_to(12.5, 14);
        cr->line_to(4, 14);
        cr->close_path();
        cr->stroke();
        cr->move_to(9.5, 2);
        cr->line_to(9.5, 5);
        cr->line_to(12.5, 5);
        cr->stroke();
    } else if (n == "open") {
        cr->move_to(1.8, 12.5);
        cr->line_to(1.8, 3.5);
        cr->line_to(6, 3.5);
        cr->line_to(7.5, 5);
        cr->line_to(12.5, 5);
        cr->line_to(12.5, 7);
        cr->stroke();
        cr->move_to(1.8, 12.5);
        cr->line_to(4, 7);
        cr->line_to(14.6, 7);
        cr->line_to(12.5, 12.5);
        cr->close_path();
        cr->stroke();
    } else if (n == "save") {
        rr(cr, 2.5, 2.5, 11, 11, 1.5);
        cr->stroke();
        cr->rectangle(5, 2.5, 5.5, 3.6);
        cr->stroke();
        rr(cr, 5, 8.5, 6, 5, 0.8);
        cr->fill();
    } else if (n == "undo" || n == "redo") {
        if (n == "redo")
            mirror();
        cr->begin_new_sub_path();
        cr->arc(8.5, 9, 4.6, M_PI * 1.1, M_PI * 2.25);
        cr->stroke();
        cr->move_to(3, 3.2);
        cr->line_to(3.6, 7.6);
        cr->line_to(7.8, 6.2);
        cr->stroke();
    } else if (n == "import" || n == "export") {
        if (n == "import") {
            ln(cr, 8, 2, 8, 10);
            cr->move_to(4.8, 7);
            cr->line_to(8, 10.2);
            cr->line_to(11.2, 7);
            cr->stroke();
            cr->move_to(2.5, 10.5);
            cr->line_to(2.5, 13.5);
        } else {
            ln(cr, 8, 10, 8, 2);
            cr->move_to(4.8, 5);
            cr->line_to(8, 1.8);
            cr->line_to(11.2, 5);
            cr->stroke();
            cr->move_to(2.5, 8.5);
            cr->line_to(2.5, 13.5);
        }
        cr->line_to(13.5, 13.5);
        cr->line_to(13.5, n == "import" ? 10.5 : 8.5);
        cr->stroke();
    } else if (n == "title") {
        ln(cr, 3, 3.5, 13, 3.5);
        ln(cr, 8, 3.5, 8, 13);
    } else if (n == "plus" || n == "zoomin") {
        if (n == "zoomin") {
            circle(cr, 7, 7, 4.5, false);
            ln(cr, 10.3, 10.3, 14, 14);
            ln(cr, 7, 5, 7, 9);
            ln(cr, 5, 7, 9, 7);
        } else {
            ln(cr, 8, 3, 8, 13);
            ln(cr, 3, 8, 13, 8);
        }
    } else if (n == "minus" || n == "zoomout") {
        if (n == "zoomout") {
            circle(cr, 7, 7, 4.5, false);
            ln(cr, 10.3, 10.3, 14, 14);
            ln(cr, 5, 7, 9, 7);
        } else {
            ln(cr, 3, 8, 13, 8);
        }
    } else if (n == "x") {
        ln(cr, 4, 4, 12, 12);
        ln(cr, 12, 4, 4, 12);
    } else if (n == "eye") {
        eye_shape(cr);
        circle(cr, 8, 8, 2.2, true);
    } else if (n == "eyeoff") {
        eye_shape(cr);
        ln(cr, 3, 13.5, 13, 2.5);
    } else if (n == "speaker") {
        speaker_body(cr);
        cr->begin_new_sub_path();
        cr->arc(8.5, 8, 3.4, -0.9, 0.9);
        cr->stroke();
        cr->begin_new_sub_path();
        cr->arc(8.5, 8, 5.8, -0.8, 0.8);
        cr->stroke();
    } else if (n == "mute") {
        speaker_body(cr);
        ln(cr, 10.5, 5.5, 14.5, 10.5);
        ln(cr, 14.5, 5.5, 10.5, 10.5);
    } else if (n == "solo") {
        cr->set_line_width(1.6);
        circle(cr, 8, 8, 3.2, false);
        circle(cr, 8, 8, 6.2, false);
    } else if (n == "lock" || n == "unlock") {
        rr(cr, 3.5, 7, 9, 6.8, 1.4);
        cr->fill();
        cr->begin_new_sub_path();
        cr->arc(n == "lock" ? 8 : 10.5, n == "lock" ? 6.8 : 6.2, 2.7, M_PI, 0);
        cr->stroke();
    } else if (n == "select") {
        cr->move_to(4, 2.5);
        cr->line_to(4, 12.5);
        cr->line_to(6.6, 10);
        cr->line_to(8.6, 14);
        cr->line_to(10.2, 13.2);
        cr->line_to(8.2, 9.3);
        cr->line_to(11.8, 9.3);
        cr->close_path();
        cr->fill();
    } else if (n == "razor") {
        circle(cr, 4.6, 11.8, 2.1, false);
        circle(cr, 11.4, 11.8, 2.1, false);
        ln(cr, 5.6, 10, 11.2, 2);
        ln(cr, 10.4, 10, 4.8, 2);
    } else if (n == "trim") {
        // ][ : two clip edges meeting at a cut, with arrows.
        ln(cr, 6.5, 3, 6.5, 13);
        ln(cr, 9.5, 3, 9.5, 13);
        ln(cr, 6.5, 3, 4.5, 3);
        ln(cr, 6.5, 13, 4.5, 13);
        ln(cr, 9.5, 3, 11.5, 3);
        ln(cr, 9.5, 13, 11.5, 13);
        ln(cr, 1.5, 8, 4.5, 8);
        ln(cr, 11.5, 8, 14.5, 8);
    } else if (n == "split") {
        ln(cr, 8, 1.5, 8, 14.5);
        rr(cr, 1.5, 5, 4.5, 6, 1);
        cr->stroke();
        rr(cr, 10, 5, 4.5, 6, 1);
        cr->stroke();
    } else if (n == "magnet") {
        cr->set_line_width(2.4);
        cr->begin_new_sub_path();
        cr->arc(8, 8, 4.4, M_PI, 0);
        cr->line_to(12.4, 13);
        cr->stroke();
        ln(cr, 3.6, 8, 3.6, 13);
    } else if (n == "link" || n == "unlink") {
        rr(cr, 1.8, 5.6, 7, 4.8, 2.4);
        cr->stroke();
        rr(cr, 7.2, 5.6, 7, 4.8, 2.4);
        cr->stroke();
        if (n == "unlink")
            ln(cr, 3, 13.5, 13, 2.5);
    } else if (n == "ripple") {
        ln(cr, 2, 4, 2, 12);
        ln(cr, 5, 8, 14, 8);
        cr->move_to(11, 5);
        cr->line_to(14, 8);
        cr->line_to(11, 11);
        cr->stroke();
    } else if (n == "search") {
        circle(cr, 7, 7, 4, false);
        ln(cr, 10, 10, 14, 14);
    } else if (n == "fullscreen") {
        const double c[4][4] = {{2, 2, 1, 1}, {14, 2, -1, 1}, {2, 14, 1, -1}, {14, 14, -1, -1}};
        for (auto &k : c) {
            cr->move_to(k[0], k[1] + 4.5 * k[3]);
            cr->line_to(k[0], k[1]);
            cr->line_to(k[0] + 4.5 * k[2], k[1]);
            cr->stroke();
        }
    } else if (n == "fit") {
        ln(cr, 2, 8, 14, 8);
        cr->move_to(4.5, 5.5);
        cr->line_to(2, 8);
        cr->line_to(4.5, 10.5);
        cr->stroke();
        cr->move_to(11.5, 5.5);
        cr->line_to(14, 8);
        cr->line_to(11.5, 10.5);
        cr->stroke();
    } else if (n == "film") {
        rr(cr, 2.5, 2.5, 11, 11, 1.5);
        cr->stroke();
        ln(cr, 5.5, 2.5, 5.5, 13.5);
        ln(cr, 10.5, 2.5, 10.5, 13.5);
    } else if (n == "music") {
        circle(cr, 5, 12, 2.2, true);
        cr->move_to(7.2, 12);
        cr->line_to(7.2, 3);
        cr->line_to(13, 4.5);
        cr->line_to(13, 10);
        cr->stroke();
        circle(cr, 11, 10.5, 2, true);
    } else if (n == "image") {
        rr(cr, 2, 3, 12, 10, 1.5);
        cr->stroke();
        cr->move_to(3, 12);
        cr->line_to(6.5, 8);
        cr->line_to(9, 10.5);
        cr->line_to(11, 8.5);
        cr->line_to(13, 11);
        cr->stroke();
        circle(cr, 10.8, 6, 1.1, true);
    } else if (n == "chev") {
        cr->move_to(5, 6.5);
        cr->line_to(8, 9.8);
        cr->line_to(11, 6.5);
        cr->stroke();
    } else if (n == "chevr") {
        cr->move_to(6.5, 5);
        cr->line_to(9.8, 8);
        cr->line_to(6.5, 11);
        cr->stroke();
    } else if (n == "check") {
        cr->set_line_width(2);
        cr->move_to(3, 8.5);
        cr->line_to(6.5, 12);
        cr->line_to(13, 4.5);
        cr->stroke();
    } else if (n == "sparkle") {
        cr->move_to(8, 1.5);
        cr->line_to(9.5, 6.5);
        cr->line_to(14.5, 8);
        cr->line_to(9.5, 9.5);
        cr->line_to(8, 14.5);
        cr->line_to(6.5, 9.5);
        cr->line_to(1.5, 8);
        cr->line_to(6.5, 6.5);
        cr->close_path();
        cr->fill();
    } else if (n == "folder") {
        cr->move_to(1.8, 12.5);
        cr->line_to(1.8, 3.5);
        cr->line_to(6, 3.5);
        cr->line_to(7.5, 5);
        cr->line_to(14.2, 5);
        cr->line_to(14.2, 12.5);
        cr->close_path();
        cr->stroke();
    } else if (n == "marker") {
        ln(cr, 4, 2, 4, 14.5);
        cr->move_to(4, 2.5);
        cr->line_to(12.5, 2.5);
        cr->line_to(10.5, 5.5);
        cr->line_to(12.5, 8.5);
        cr->line_to(4, 8.5);
        cr->close_path();
        cr->fill();
    } else if (n == "trash") {
        ln(cr, 2.5, 4, 13.5, 4);
        cr->move_to(6, 4);
        cr->line_to(6.5, 2);
        cr->line_to(9.5, 2);
        cr->line_to(10, 4);
        cr->stroke();
        cr->move_to(3.8, 4);
        cr->line_to(4.6, 14);
        cr->line_to(11.4, 14);
        cr->line_to(12.2, 4);
        cr->stroke();
        ln(cr, 6.8, 6.5, 6.8, 11.5);
        ln(cr, 9.2, 6.5, 9.2, 11.5);
    } else if (n == "help") {
        circle(cr, 8, 8, 6.3, false);
        cr->begin_new_sub_path();
        cr->arc(8, 6.3, 2.2, M_PI, M_PI * 2.4);
        cr->line_to(8, 9.6);
        cr->stroke();
        circle(cr, 8, 11.9, 0.95, true);
    } else if (n == "keyboard") {
        rr(cr, 1.5, 4, 13, 8.5, 1.5);
        cr->stroke();
        for (int i = 0; i < 4; ++i)
            circle(cr, 4.2 + i * 2.55, 6.8, 0.6, true);
        ln(cr, 5, 9.8, 11, 9.8);
    } else if (n == "transition") {
        rr(cr, 1.5, 3.5, 8, 9, 1.2);
        cr->stroke();
        rr(cr, 6.5, 3.5, 8, 9, 1.2);
        cr->fill();
    } else if (n == "copy") {
        rr(cr, 5, 5, 8.5, 9, 1.2);
        cr->stroke();
        cr->move_to(3, 10.5);
        cr->line_to(2.5, 10.5);
        cr->line_to(2.5, 2.5);
        cr->line_to(10.5, 2.5);
        cr->line_to(10.5, 3);
        cr->stroke();
    } else if (n == "gear") {
        circle(cr, 8, 8, 2.3, false);
        for (int i = 0; i < 8; ++i) {
            const double a = i * M_PI / 4;
            ln(cr, 8 + std::cos(a) * 4.6, 8 + std::sin(a) * 4.6, 8 + std::cos(a) * 6.4, 8 + std::sin(a) * 6.4);
        }
        circle(cr, 8, 8, 4.6, false);
    } else if (n == "compare") {
        rr(cr, 1.5, 3, 13, 10, 1.5);
        cr->stroke();
        cr->rectangle(1.5, 3, 6.5, 10);
        cr->fill();
        ln(cr, 8, 1.5, 8, 14.5);
    }
    cr->restore();
}

Icon::Icon(const std::string &name, int size) : name_(name), size_(size) {
    set_size_request(size, size);
    set_valign(Gtk::ALIGN_CENTER);
    set_halign(Gtk::ALIGN_CENTER);
}

void Icon::set(const std::string &name) {
    if (name == name_)
        return;
    name_ = name;
    queue_draw();
}

bool Icon::on_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    const int w = get_allocated_width(), h = get_allocated_height();
    if (a_ >= 0) {
        cr->set_source_rgba(r_, g_, b_, a_);
    } else {
        // The text colour of the nearest styled parent (button label colour).
        auto ctx = get_style_context();
        Gdk::RGBA c = ctx->get_color(ctx->get_state());
        Gtk::Widget *p = get_parent();
        if (p) {
            if (auto *b = dynamic_cast<Gtk::Button *>(p->get_parent() ? p->get_parent() : p))
                c = b->get_style_context()->get_color(b->get_style_context()->get_state());
            else if (auto *b2 = dynamic_cast<Gtk::Button *>(p))
                c = b2->get_style_context()->get_color(b2->get_style_context()->get_state());
        }
        cr->set_source_rgba(c.get_red(), c.get_green(), c.get_blue(), c.get_alpha());
    }
    cr->translate(std::floor((w - size_) / 2.0), std::floor((h - size_) / 2.0));
    glyph::draw(cr, name_, size_);
    return true;
}

namespace {
template <typename B>
B *make(const std::string &g, const std::string &tip, const std::string &label, const std::string &css) {
    auto *b = Gtk::manage(new B());
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    auto *icon = Gtk::manage(new Icon(g, 16));
    icon->set_name("glyph");
    box->pack_start(*icon, Gtk::PACK_SHRINK);
    if (!label.empty()) {
        auto *l = Gtk::manage(new Gtk::Label(label));
        box->pack_start(*l, Gtk::PACK_SHRINK);
    }
    box->set_halign(Gtk::ALIGN_CENTER);
    b->add(*box);
    if (!tip.empty())
        b->set_tooltip_text(tip);
    b->set_focus_on_click(false);
    if (!css.empty())
        b->get_style_context()->add_class(css);
    // Redraw the glyph when the button's state (hover, checked, disabled) changes.
    b->signal_state_flags_changed().connect([icon](Gtk::StateFlags) { icon->queue_draw(); });
    return b;
}
}  // namespace

Gtk::Button *button(const std::string &g, const std::string &tip, const std::string &label, const std::string &css) {
    return make<Gtk::Button>(g, tip, label, css);
}

Gtk::ToggleButton *toggle(const std::string &g, const std::string &tip, const std::string &label,
                          const std::string &css) {
    return make<Gtk::ToggleButton>(g, tip, label, css);
}

void set_button_glyph(Gtk::Button &b, const std::string &g) {
    if (auto *box = dynamic_cast<Gtk::Box *>(b.get_child()))
        for (auto *w : box->get_children())
            if (auto *icon = dynamic_cast<Icon *>(w)) {
                icon->set(g);
                return;
            }
}

}  // namespace glyph
