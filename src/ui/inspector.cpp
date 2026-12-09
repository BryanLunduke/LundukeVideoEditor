// SPDX-License-Identifier: GPL-3.0-or-later
#include "inspector.hpp"

#include "../engine/effects.hpp"
#include "../engine/overlay_render.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <set>

using namespace lve;

namespace {

Gdk::RGBA to_rgba(std::uint32_t argb) {
    Gdk::RGBA c;
    c.set_rgba(((argb >> 16) & 255) / 255.0, ((argb >> 8) & 255) / 255.0, (argb & 255) / 255.0,
               ((argb >> 24) & 255) / 255.0);
    return c;
}

std::uint32_t from_rgba(const Gdk::RGBA &c) {
    auto b = [](double v) { return std::uint32_t(std::clamp(int(std::lround(v * 255)), 0, 255)); };
    return (b(c.get_alpha()) << 24) | (b(c.get_red()) << 16) | (b(c.get_green()) << 8) | b(c.get_blue());
}

Gtk::Label *row_label(const std::string &t) {
    auto *l = Gtk::manage(new Gtk::Label(t));
    l->set_xalign(0);
    return l;
}

const char *kAnimNames[] = {"None", "Fade", "Slide up"};

}  // namespace

Inspector::Inspector(Editor &editor) : editor_(editor) {
    get_style_context()->add_class("lve-inspector");
    set_size_request(300, -1);
    build_clip_tab();
    build_text_tab();
    build_effects_tab();
    editor_.signal_selection.connect([this] { sync(); });
    editor_.signal_changed.connect([this] { sync(); });
    sync();
}

Gtk::SpinButton *Inspector::spin(double lo, double hi, double step, int digits) {
    auto adj = Gtk::Adjustment::create(lo, lo, hi, step, step * 10, 0);
    auto *s = Gtk::manage(new Gtk::SpinButton(adj, step, digits));
    s->set_numeric(true);
    s->set_width_chars(5);
    return s;
}

void Inspector::change(const std::string &label, const std::function<void(Project &, Clip &)> &fn, bool merge) {
    if (syncing_)
        return;
    const int id = editor_.selected();
    if (!id)
        return;
    auto apply = [&](Project &p) {
        if (!p.editable(id))
            return false;
        Clip *c = p.clip(id);
        fn(p, *c);
        p.touch();
        return true;
    };
    if (editor_.dragging())
        editor_.drag(apply);
    else
        editor_.edit(label, apply, merge ? label + "#" + std::to_string(id) : std::string());
}

void Inspector::bind_drag(Gtk::Range &r, const std::string &label) {
    r.signal_button_press_event().connect(
        [this, label](GdkEventButton *) {
            if (editor_.selected() && !editor_.dragging())
                editor_.begin_drag(label);
            return false;
        },
        false);
    r.signal_button_release_event().connect(
        [this](GdkEventButton *) {
            if (editor_.dragging())
                editor_.end_drag();
            return false;
        },
        false);
}

void Inspector::build_clip_tab() {
    clip_box_.set_border_width(10);
    clip_empty_.set_text("Select a clip on the timeline.");
    clip_empty_.get_style_context()->add_class("dim-label");
    clip_box_.pack_start(clip_empty_, Gtk::PACK_SHRINK);

    clip_title_.set_xalign(0);
    clip_box_.pack_start(clip_title_, Gtk::PACK_SHRINK);
    name_.signal_activate().connect([this] {
        const std::string n = name_.get_text();
        change("Rename clip", [n](Project &, Clip &c) { c.name = n; });
    });
    name_.signal_focus_out_event().connect([this](GdkEventFocus *) {
        const Clip *c = editor_.project.clip(editor_.selected());
        if (c && c->name != name_.get_text()) {
            const std::string n = name_.get_text();
            change("Rename clip", [n](Project &, Clip &cl) { cl.name = n; });
        }
        return false;
    });
    clip_box_.pack_start(name_, Gtk::PACK_SHRINK);
    clip_info_.set_xalign(0);
    clip_info_.set_line_wrap(true);
    clip_info_.get_style_context()->add_class("dim-label");
    clip_box_.pack_start(clip_info_, Gtk::PACK_SHRINK);
    clip_times_.set_xalign(0);
    clip_box_.pack_start(clip_times_, Gtk::PACK_SHRINK);

    // Picture.
    picture_box_.pack_start(*heading("Position"), Gtk::PACK_SHRINK);
    picture_box_.pack_start(fit_, Gtk::PACK_SHRINK);
    fit_.signal_toggled().connect([this] {
        const bool on = fit_.get_active();
        change(on ? "Fit to frame" : "Free placement", [on](Project &p, Clip &c) {
            if (c.fit && !on) {
                c.xf.x = 0;
                c.xf.y = 0;
                c.xf.scale = 1;
            }
            c.fit = on;
            (void)p;
        });
    });
    xf_grid_.set_row_spacing(4);
    xf_grid_.set_column_spacing(6);
    x_ = spin(-8000, 8000, 1, 0);
    y_ = spin(-8000, 8000, 1, 0);
    scale_ = spin(1, 800, 1, 0);
    rot_ = spin(-360, 360, 1, 0);
    xf_grid_.attach(*row_label("X"), 0, 0);
    xf_grid_.attach(*x_, 1, 0);
    xf_grid_.attach(*row_label("Y"), 2, 0);
    xf_grid_.attach(*y_, 3, 0);
    xf_grid_.attach(*row_label("Scale %"), 0, 1);
    xf_grid_.attach(*scale_, 1, 1);
    xf_grid_.attach(*row_label("Rotate \u00b0"), 2, 1);
    xf_grid_.attach(*rot_, 3, 1);
    picture_box_.pack_start(xf_grid_, Gtk::PACK_SHRINK);
    x_->signal_value_changed().connect([this] {
        const double v = x_->get_value();
        change("Move", [v](Project &, Clip &c) { c.xf.x = v; });
    });
    y_->signal_value_changed().connect([this] {
        const double v = y_->get_value();
        change("Move", [v](Project &, Clip &c) { c.xf.y = v; });
    });
    scale_->signal_value_changed().connect([this] {
        const double v = scale_->get_value() / 100.0;
        change("Scale", [v](Project &, Clip &c) { c.xf.scale = v; });
    });
    rot_->signal_value_changed().connect([this] {
        const double v = rot_->get_value();
        change("Rotate", [v](Project &, Clip &c) { c.xf.rotation = v; });
    });
    picture_box_.pack_start(*row_label("Opacity"), Gtk::PACK_SHRINK);
    opacity_.set_range(0, 100);
    opacity_.set_increments(1, 10);
    opacity_.set_digits(0);
    opacity_.set_value_pos(Gtk::POS_RIGHT);
    bind_drag(opacity_, "Opacity");
    opacity_.signal_value_changed().connect([this] {
        const double v = opacity_.get_value() / 100.0;
        change("Opacity", [v](Project &, Clip &c) { c.xf.opacity = v; });
    });
    picture_box_.pack_start(opacity_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(picture_box_, Gtk::PACK_SHRINK);

    // Audio.
    audio_box_.pack_start(*heading("Audio"), Gtk::PACK_SHRINK);
    audio_box_.pack_start(*row_label("Volume %"), Gtk::PACK_SHRINK);
    volume_.set_range(0, 200);
    volume_.set_increments(1, 10);
    volume_.set_digits(0);
    volume_.set_value_pos(Gtk::POS_RIGHT);
    volume_.add_mark(100, Gtk::POS_BOTTOM, "");
    bind_drag(volume_, "Clip volume");
    volume_.signal_value_changed().connect([this] {
        const double v = volume_.get_value() / 100.0;
        change("Clip volume", [v](Project &, Clip &c) { c.volume = v; });
    });
    audio_box_.pack_start(volume_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(audio_box_, Gtk::PACK_SHRINK);

    auto *edit_heading = heading("Edit");
    edit_heading->set_name("edit-heading");
    clip_box_.pack_start(*edit_heading, Gtk::PACK_SHRINK);
    linked_.set_data("heading", edit_heading);
    linked_.set_tooltip_text("Linked video and audio move and trim together (Ctrl+L)");
    linked_.signal_toggled().connect([this] {
        if (syncing_)
            return;
        const int id = editor_.selected();
        const bool on = linked_.get_active();
        editor_.edit(on ? "Link" : "Unlink", [id, on](Project &p) {
            const Clip *c = p.clip(id);
            if (!c || !p.editable(id))
                return false;
            if (on)
                return c->pair && p.clip(c->pair) && p.link(id, c->pair);
            if (!c->link)
                return false;
            p.unlink(id);
            return true;
        });
    });
    clip_box_.pack_start(linked_, Gtk::PACK_SHRINK);
    auto *xrow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    xrow->pack_start(*row_label("Crossfade in (s)"), Gtk::PACK_EXPAND_WIDGET);
    xfade_ = spin(0, 10, 0.1, 1);
    xfade_->set_tooltip_text("Dissolve from the clip right before this one");
    xfade_->signal_value_changed().connect([this] {
        if (syncing_)
            return;
        const int id = editor_.selected();
        const Micros len = Micros(std::lround(xfade_->get_value() * kSecond));
        editor_.edit("Crossfade", [id, len](Project &p) { return p.editable(id) && p.set_transition(id, len) >= 0; });
    });
    xrow->pack_start(*xfade_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(*xrow, Gtk::PACK_SHRINK);

    auto *sc = Gtk::manage(new Gtk::ScrolledWindow());
    sc->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    sc->add(clip_box_);
    append_page(*sc, "Clip");
}

void Inspector::build_text_tab() {
    text_box_.set_border_width(10);
    text_empty_.set_text("Select a text clip, or add one from Titles.");
    text_empty_.set_line_wrap(true);
    text_empty_.get_style_context()->add_class("dim-label");
    text_box_.pack_start(text_empty_, Gtk::PACK_SHRINK);

    auto &tc = text_controls_;
    tc.pack_start(*heading("Text"), Gtk::PACK_SHRINK);
    auto *tf = Gtk::manage(new Gtk::Frame());
    text_.set_wrap_mode(Gtk::WRAP_WORD_CHAR);
    text_.set_size_request(-1, 64);
    text_.set_border_width(4);
    tf->add(text_);
    tc.pack_start(*tf, Gtk::PACK_SHRINK);
    auto *hint = row_label("First line: title. Next lines: subtitle.");
    hint->get_style_context()->add_class("dim-label");
    tc.pack_start(*hint, Gtk::PACK_SHRINK);
    text_.get_buffer()->signal_changed().connect([this] {
        const std::string t = text_.get_buffer()->get_text();
        change("Edit text", [t](Project &, Clip &c) {
            c.text.text = t;
            const auto nl = t.find('\n');
            c.name = nl == std::string::npos ? t : t.substr(0, nl);
            if (c.name.empty())
                c.name = "Text";
        });
    });

    tc.pack_start(*heading("Font"), Gtk::PACK_SHRINK);
    {
        // Families on this system, the common ones first.
        std::vector<Glib::RefPtr<Pango::FontFamily>> fams = Gtk::Label().get_pango_context()->list_families();
        std::set<std::string> have;
        for (auto &f : fams)
            have.insert(f->get_name());
        std::vector<std::string> names = {"Sans", "Serif", "Monospace"};
        for (const auto &n : have)
            if (std::find(names.begin(), names.end(), n) == names.end())
                names.push_back(n);
        for (const auto &n : names)
            font_.append(n, n);
    }
    font_.signal_changed().connect([this] {
        const std::string f = font_.get_active_id();
        if (!f.empty())
            change("Font", [f](Project &, Clip &c) { c.text.font = f; });
    });
    tc.pack_start(font_, Gtk::PACK_SHRINK);
    auto *frow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    size_ = spin(8, 400, 1, 0);
    size_->signal_value_changed().connect([this] {
        const double v = size_->get_value();
        change("Text size", [v](Project &, Clip &c) { c.text.size = v; });
    });
    bold_.set_label("B");
    bold_.set_tooltip_text("Bold");
    italic_.set_label("I");
    italic_.set_tooltip_text("Italic");
    bold_.signal_toggled().connect([this] {
        const bool v = bold_.get_active();
        change("Bold", [v](Project &, Clip &c) { c.text.bold = v; });
    });
    italic_.signal_toggled().connect([this] {
        const bool v = italic_.get_active();
        change("Italic", [v](Project &, Clip &c) { c.text.italic = v; });
    });
    align_.append("0", "Left");
    align_.append("1", "Centre");
    align_.append("2", "Right");
    align_.signal_changed().connect([this] {
        const int v = std::atoi(align_.get_active_id().c_str());
        change("Align text", [v](Project &, Clip &c) { c.text.align = v; });
    });
    frow->pack_start(*size_, Gtk::PACK_SHRINK);
    frow->pack_start(bold_, Gtk::PACK_SHRINK);
    frow->pack_start(italic_, Gtk::PACK_SHRINK);
    frow->pack_start(align_, Gtk::PACK_EXPAND_WIDGET);
    tc.pack_start(*frow, Gtk::PACK_SHRINK);

    tc.pack_start(*heading("Style"), Gtk::PACK_SHRINK);
    auto *g = Gtk::manage(new Gtk::Grid());
    g->set_row_spacing(4);
    g->set_column_spacing(6);
    color_.set_use_alpha(true);
    outline_.set_use_alpha(true);
    box_color_.set_use_alpha(true);
    accent_.set_use_alpha(false);
    outline_w_ = spin(0, 40, 0.5, 1);
    pad_ = spin(0, 200, 1, 0);
    g->attach(*row_label("Colour"), 0, 0);
    g->attach(color_, 1, 0);
    g->attach(*row_label("Outline"), 0, 1);
    g->attach(outline_, 1, 1);
    g->attach(*outline_w_, 2, 1);
    g->attach(shadow_, 0, 2, 3, 1);
    g->attach(box_, 0, 3);
    g->attach(box_color_, 1, 3);
    g->attach(accent_on_, 0, 4);
    g->attach(accent_, 1, 4);
    g->attach(*row_label("Padding"), 0, 5);
    g->attach(*pad_, 1, 5);
    tc.pack_start(*g, Gtk::PACK_SHRINK);
    color_.signal_color_set().connect([this] {
        const auto v = from_rgba(color_.get_rgba());
        change("Text colour", [v](Project &, Clip &c) { c.text.color = v; });
    });
    outline_.signal_color_set().connect([this] {
        const auto v = from_rgba(outline_.get_rgba());
        change("Outline colour", [v](Project &, Clip &c) {
            c.text.outline = v;
            if (c.text.outline_width <= 0)
                c.text.outline_width = 2;
        });
    });
    outline_w_->signal_value_changed().connect([this] {
        const double v = outline_w_->get_value();
        change("Outline width", [v](Project &, Clip &c) { c.text.outline_width = v; });
    });
    shadow_.signal_toggled().connect([this] {
        const bool v = shadow_.get_active();
        change("Shadow", [v](Project &, Clip &c) { c.text.shadow = v; });
    });
    box_.signal_toggled().connect([this] {
        const bool v = box_.get_active();
        change("Text box", [v](Project &, Clip &c) { c.text.box = v; });
    });
    box_color_.signal_color_set().connect([this] {
        const auto v = from_rgba(box_color_.get_rgba());
        change("Box colour", [v](Project &, Clip &c) {
            c.text.box_color = v;
            c.text.box = true;
        });
    });
    accent_on_.signal_toggled().connect([this] {
        const bool on = accent_on_.get_active();
        const auto v = from_rgba(accent_.get_rgba()) | 0xff000000u;
        change("Accent bar", [on, v](Project &, Clip &c) { c.text.accent = on ? v : 0; });
    });
    accent_.signal_color_set().connect([this] {
        const auto v = from_rgba(accent_.get_rgba()) | 0xff000000u;
        change("Accent colour", [v](Project &, Clip &c) { c.text.accent = v; });
    });
    pad_->signal_value_changed().connect([this] {
        const int v = int(pad_->get_value());
        change("Padding", [v](Project &, Clip &c) { c.text.padding = v; });
    });

    tc.pack_start(*heading("Position"), Gtk::PACK_SHRINK);
    position_.append("custom", "Custom (drag on the preview)");
    position_.append("lower", "Lower third");
    position_.append("centre", "Centre");
    position_.append("top", "Top");
    position_.append("bottom", "Bottom centre");
    position_.signal_changed().connect([this] {
        const std::string id = position_.get_active_id();
        if (id.empty() || id == "custom" || syncing_)
            return;
        change("Text position", [id](Project &p, Clip &c) {
            int w = 0, h = 0;
            text_size(c.text, c.xf.scale, w, h);
            const double m = p.height * 0.06;
            if (id == "lower") {
                c.xf.x = p.width * 0.06;
                c.xf.y = p.height * 0.72;
            } else if (id == "centre") {
                c.xf.x = (p.width - w) / 2.0;
                c.xf.y = (p.height - h) / 2.0;
            } else if (id == "top") {
                c.xf.x = (p.width - w) / 2.0;
                c.xf.y = m;
            } else {
                c.xf.x = (p.width - w) / 2.0;
                c.xf.y = p.height - h - m;
            }
            c.xf.x = std::round(c.xf.x);
            c.xf.y = std::round(c.xf.y);
        });
    });
    tc.pack_start(position_, Gtk::PACK_SHRINK);
    auto *prow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    tx_ = spin(-8000, 8000, 1, 0);
    ty_ = spin(-8000, 8000, 1, 0);
    prow->pack_start(*row_label("X"), Gtk::PACK_SHRINK);
    prow->pack_start(*tx_, Gtk::PACK_SHRINK);
    prow->pack_start(*row_label("Y"), Gtk::PACK_SHRINK);
    prow->pack_start(*ty_, Gtk::PACK_SHRINK);
    tx_->signal_value_changed().connect([this] {
        const double v = tx_->get_value();
        change("Move text", [v](Project &, Clip &c) { c.xf.x = v; });
    });
    ty_->signal_value_changed().connect([this] {
        const double v = ty_->get_value();
        change("Move text", [v](Project &, Clip &c) { c.xf.y = v; });
    });
    tc.pack_start(*prow, Gtk::PACK_SHRINK);

    tc.pack_start(*heading("Animate"), Gtk::PACK_SHRINK);
    auto *arow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    for (int i = 0; i < 3; ++i) {
        anim_in_.append(std::to_string(i), kAnimNames[i]);
        anim_out_.append(std::to_string(i), kAnimNames[i]);
    }
    anim_in_.signal_changed().connect([this] {
        const auto v = TextAnim(std::atoi(anim_in_.get_active_id().c_str()));
        change("Animate in", [v](Project &, Clip &c) { c.text.anim_in = v; });
    });
    anim_out_.signal_changed().connect([this] {
        const auto v = TextAnim(std::atoi(anim_out_.get_active_id().c_str()));
        change("Animate out", [v](Project &, Clip &c) { c.text.anim_out = v; });
    });
    arow->pack_start(*row_label("In"), Gtk::PACK_SHRINK);
    arow->pack_start(anim_in_, Gtk::PACK_EXPAND_WIDGET);
    arow->pack_start(*row_label("Out"), Gtk::PACK_SHRINK);
    arow->pack_start(anim_out_, Gtk::PACK_EXPAND_WIDGET);
    tc.pack_start(*arow, Gtk::PACK_SHRINK);

    text_box_.pack_start(text_controls_, Gtk::PACK_SHRINK);
    auto *sc = Gtk::manage(new Gtk::ScrolledWindow());
    sc->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    sc->add(text_box_);
    append_page(*sc, "Text");
}

void Inspector::build_effects_tab() {
    fx_box_.set_border_width(10);
    fx_title_.set_xalign(0);
    fx_title_.set_line_wrap(true);
    fx_box_.pack_start(fx_title_, Gtk::PACK_SHRINK);
    auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    fx_add_.set_label("Add effect \u25be");
    fx_add_.set_popup(fx_menu_);
    row->pack_start(fx_add_, Gtk::PACK_SHRINK);
    compare_.set_tooltip_text("Show the picture without effects on the left half of the preview");
    compare_.signal_toggled().connect([this] { signal_compare.emit(compare_.get_active()); });
    row->pack_end(compare_, Gtk::PACK_SHRINK);
    fx_box_.pack_start(*row, Gtk::PACK_SHRINK);
    fx_scroll_.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    fx_scroll_.add(fx_list_);
    fx_box_.pack_start(fx_scroll_, Gtk::PACK_EXPAND_WIDGET);
    append_page(fx_box_, "Effects");
}

void Inspector::add_effect(const std::string &type) {
    const int id = editor_.selected();
    const EffectInfo *info = effect_info(type);
    if (!info)
        return;
    editor_.edit("Add " + info->name, [id, type, info](Project &p) {
        Clip *c = p.clip(id);
        if (!c || !p.editable(id))
            return false;
        const Track *t = p.track_of(id);
        if (info->audio != (t->kind == TrackKind::Audio))
            return false;
        if (c->effect(type))
            return false;  // one of each
        c->effects.push_back(make_effect(type));
        p.touch();
        return true;
    });
    show_effects_tab();
}

void Inspector::sync() {
    syncing_ = true;
    const int id = editor_.selected();
    const Project &p = editor_.project;
    const Clip *c = p.clip(id);
    const Track *t = c ? p.track_of(id) : nullptr;
    const bool any = c != nullptr;
    const bool locked = t && t->locked;
    clip_empty_.set_visible(!any);
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&clip_title_, &name_, &clip_info_, &clip_times_, &picture_box_,
                                                               &audio_box_, &linked_})
        w->set_visible(any);
    xfade_->get_parent()->set_visible(any);
    static_cast<Gtk::Widget *>(linked_.get_data("heading"))->set_visible(any);
    if (any) {
        const bool audio = t->kind == TrackKind::Audio;
        const char *kind = c->kind == ClipKind::Text ? "Text" : c->kind == ClipKind::Image ? "Image" : audio ? "Audio" : "Video";
        clip_title_.set_markup(std::string("<b>") + kind + " clip</b>  \u00b7  " + Glib::Markup::escape_text(t->name) +
                               (locked ? "  (locked)" : ""));
        if (name_.get_text() != c->name && !name_.has_focus())
            name_.set_text(c->name);
        std::string info;
        if (const MediaItem *m = p.media_item(c->path)) {
            if (m->width)
                info += std::to_string(m->width) + "\u00d7" + std::to_string(m->height);
            if (m->fps > 0)
                info += "  \u00b7  " + Glib::ustring::format(std::fixed, std::setprecision(2), m->fps) + " fps";
            if (!m->codecs.empty())
                info += "  \u00b7  " + m->codecs;
            if (!Glib::file_test(c->path, Glib::FILE_TEST_EXISTS))
                info += "\nOffline: " + c->path;
        } else if (!c->path.empty() && !Glib::file_test(c->path, Glib::FILE_TEST_EXISTS)) {
            info = "Offline: " + c->path;
        }
        clip_info_.set_text(info);
        clip_info_.set_visible(!info.empty());
        const double fps = p.fps();
        clip_times_.set_text("Start " + format_time(c->start, fps) + "   Length " + format_time(c->duration(), fps));
        picture_box_.set_visible(!audio);
        audio_box_.set_visible(audio);
        fit_.set_visible(c->kind != ClipKind::Text);
        fit_.set_active(c->fit && c->kind != ClipKind::Text);
        xf_grid_.set_sensitive(!c->fit || c->kind == ClipKind::Text);
        x_->set_value(c->xf.x);
        y_->set_value(c->xf.y);
        scale_->set_value(c->xf.scale * 100);
        rot_->set_value(c->xf.rotation);
        opacity_.set_value(c->xf.opacity * 100);
        volume_.set_value(c->volume * 100);
        linked_.set_active(c->link != 0);
        linked_.set_sensitive(c->link != 0 || (c->pair && p.clip(c->pair)));
        const Clip *prev = p.previous_adjacent(id);
        xfade_->set_sensitive(prev != nullptr && !locked);
        xfade_->set_value(double(c->transition) / kSecond);
        clip_box_.set_sensitive(true);
        for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&name_, &picture_box_, &audio_box_, &linked_})
            w->set_sensitive(!locked);
        linked_.set_sensitive(!locked && (c->link != 0 || (c->pair && p.clip(c->pair))));
        linked_.set_visible(c->kind == ClipKind::Media);
    }

    const bool text = c && c->kind == ClipKind::Text;
    text_empty_.set_visible(!text);
    text_controls_.set_visible(text);
    if (text) {
        text_controls_.set_sensitive(!locked);
        const TextStyle &s = c->text;
        if (shown_clip_ != id || (text_.get_buffer()->get_text() != s.text && !text_.has_focus()))
            text_.get_buffer()->set_text(s.text);
        if (!font_.set_active_id(s.font)) {
            font_.append(s.font, s.font);
            font_.set_active_id(s.font);
        }
        size_->set_value(s.size);
        bold_.set_active(s.bold);
        italic_.set_active(s.italic);
        align_.set_active_id(std::to_string(std::clamp(s.align, 0, 2)));
        color_.set_rgba(to_rgba(s.color));
        outline_.set_rgba(to_rgba(s.outline));
        outline_w_->set_value(s.outline_width);
        shadow_.set_active(s.shadow);
        box_.set_active(s.box);
        box_color_.set_rgba(to_rgba(s.box_color));
        accent_on_.set_active(s.accent != 0);
        if (s.accent)
            accent_.set_rgba(to_rgba(s.accent));
        pad_->set_value(s.padding);
        position_.set_active_id("custom");
        tx_->set_value(c->xf.x);
        ty_->set_value(c->xf.y);
        anim_in_.set_active_id(std::to_string(int(s.anim_in)));
        anim_out_.set_active_id(std::to_string(int(s.anim_out)));
    }
    shown_clip_ = id;
    sync_effects();
    syncing_ = false;
}

void Inspector::sync_effects() {
    const int id = editor_.selected();
    const Project &p = editor_.project;
    const Clip *c = p.clip(id);
    const Track *t = c ? p.track_of(id) : nullptr;
    const bool audio = t && t->kind == TrackKind::Audio;

    // Rebuild the cards only when the list itself changed; slider values
    // update in place, so a drag is not interrupted.
    std::string sig = std::to_string(id) + (t && t->locked ? "L" : "");
    if (c)
        for (const auto &e : c->effects)
            sig += "|" + e.type;
    if (sig == effects_sig_) {
        // Update values.
        auto cards = fx_list_.get_children();
        for (std::size_t i = 0; c && i < cards.size() && i < c->effects.size(); ++i) {
            auto *card = static_cast<Gtk::Frame *>(cards[i]);
            auto *ranges = static_cast<std::vector<std::pair<std::string, Gtk::Range *>> *>(card->get_data("ranges"));
            auto *chk = static_cast<Gtk::CheckButton *>(card->get_data("enable"));
            if (chk)
                chk->set_active(c->effects[i].enabled);
            if (ranges)
                for (auto &[key, r] : *ranges)
                    if (!r->has_grab())
                        r->set_value(effect_value(c->effects[i], key));
        }
        return;
    }
    effects_sig_ = sig;
    for (auto *w : fx_list_.get_children()) {
        fx_list_.remove(*w);
        delete w;
    }
    for (auto *w : fx_menu_.get_children())
        fx_menu_.remove(*w);

    if (!c) {
        fx_title_.set_text("Select a clip to add effects.");
        fx_add_.set_sensitive(false);
        return;
    }
    fx_title_.set_markup("<b>" + Glib::Markup::escape_text(c->name) + "</b>" + (c->effects.empty() ? "\nNo effects yet." : ""));
    fx_add_.set_sensitive(!t->locked);
    for (const auto &info : effect_catalog()) {
        if (info.audio != audio)
            continue;
        auto *mi = Gtk::manage(new Gtk::MenuItem(info.name));
        mi->set_sensitive(!c->effect(info.type));
        const std::string type = info.type;
        mi->signal_activate().connect([this, type] { add_effect(type); });
        fx_menu_.append(*mi);
    }
    fx_menu_.show_all();

    for (std::size_t i = 0; i < c->effects.size(); ++i) {
        const Effect &e = c->effects[i];
        const EffectInfo *info = effect_info(e.type);
        if (!info)
            continue;
        auto *card = new Gtk::Frame();
        card->get_style_context()->add_class("lve-effect-card");
        auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 2));
        box->set_border_width(6);
        auto *head = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
        auto *en = Gtk::manage(new Gtk::CheckButton());
        en->set_active(e.enabled);
        en->set_tooltip_text("On / off");
        auto *name = Gtk::manage(new Gtk::Label());
        name->set_markup("<b>" + Glib::Markup::escape_text(info->name) + "</b>");
        name->set_xalign(0);
        auto *reset = Gtk::manage(new Gtk::Button("Reset"));
        reset->set_relief(Gtk::RELIEF_NONE);
        auto *rm = Gtk::manage(new Gtk::Button("\u2715"));
        rm->set_relief(Gtk::RELIEF_NONE);
        rm->set_tooltip_text("Remove effect");
        head->pack_start(*en, Gtk::PACK_SHRINK);
        head->pack_start(*name, Gtk::PACK_EXPAND_WIDGET);
        head->pack_start(*reset, Gtk::PACK_SHRINK);
        head->pack_start(*rm, Gtk::PACK_SHRINK);
        box->pack_start(*head, Gtk::PACK_SHRINK);
        const std::string type = e.type;
        en->signal_toggled().connect([this, type, en] {
            if (syncing_)
                return;
            const bool on = en->get_active();
            change(on ? "Enable effect" : "Disable effect", [type, on](Project &, Clip &cl) {
                for (auto &x : cl.effects)
                    if (x.type == type)
                        x.enabled = on;
            });
        });
        reset->signal_clicked().connect([this, type] {
            change("Reset effect", [type](Project &, Clip &cl) {
                for (auto &x : cl.effects)
                    if (x.type == type)
                        x = make_effect(type);
            });
        });
        rm->signal_clicked().connect([this, type] {
            // Deferred: this button is destroyed by the rebuild.
            Glib::signal_idle().connect_once([this, type] {
                change("Remove effect", [type](Project &, Clip &cl) {
                    cl.effects.erase(std::remove_if(cl.effects.begin(), cl.effects.end(),
                                                    [&](const Effect &x) { return x.type == type; }),
                                     cl.effects.end());
                });
            });
        });
        auto *ranges = new std::vector<std::pair<std::string, Gtk::Range *>>();
        for (const auto &prm : info->params) {
            auto *l = row_label(prm.label + (prm.unit.empty() ? "" : " (" + prm.unit + ")"));
            box->pack_start(*l, Gtk::PACK_SHRINK);
            auto *s = Gtk::manage(new Gtk::Scale(Gtk::ORIENTATION_HORIZONTAL));
            s->set_range(prm.min, prm.max);
            s->set_increments(prm.step, prm.step * 10);
            s->set_digits(prm.digits);
            s->set_value_pos(Gtk::POS_RIGHT);
            s->set_value(effect_value(e, prm.key));
            if (prm.def > prm.min && prm.def < prm.max)
                s->add_mark(prm.def, Gtk::POS_BOTTOM, "");
            bind_drag(*s, info->name);
            const std::string key = prm.key;
            s->signal_value_changed().connect([this, type, key, s] {
                if (syncing_)
                    return;
                const double v = s->get_value();
                change("Effect", [type, key, v](Project &, Clip &cl) {
                    for (auto &x : cl.effects)
                        if (x.type == type)
                            x.params[key] = v;
                });
            });
            box->pack_start(*s, Gtk::PACK_SHRINK);
            ranges->push_back({key, s});
        }
        card->set_data("ranges", ranges, [](void *d) { delete static_cast<std::vector<std::pair<std::string, Gtk::Range *>> *>(d); });
        card->set_data("enable", en);
        card->set_sensitive(!t->locked);
        card->add(*box);
        fx_list_.pack_start(*card, Gtk::PACK_SHRINK);
    }
    fx_list_.show_all();
}
