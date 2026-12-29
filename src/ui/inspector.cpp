// SPDX-License-Identifier: GPL-3.0-or-later
#include "inspector.hpp"

#include "../engine/compositor.hpp"
#include "../engine/effects.hpp"
#include "../engine/overlay_render.hpp"
#include "../engine/timeline.hpp"
#include "glyphs.hpp"
#include "render_util.hpp"
#include "theme.hpp"
#include "lru_cache.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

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
    l->get_style_context()->add_class("dim-label");
    return l;
}

Gtk::ScrolledWindow *scroller(Gtk::Widget &child) {
    auto *sc = Gtk::manage(new Gtk::ScrolledWindow());
    sc->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    sc->set_min_content_width(120);
    child.set_hexpand(true);
    sc->add(child);
    return sc;
}

const char *kAnimNames[] = {"None", "Fade", "Slide up", "Roll", "Crawl"};
constexpr int kThumbW = 84;

void mix_sig(std::string &s, const std::string &part) {
    s += '|';
    s += part;
}

// Fields that change the gallery picture: trim, speed, interpret, grade,
// and the clip's current effect parameters.
std::string thumb_clip_sig(const Clip &c) {
    std::string s = c.path;
    mix_sig(s, std::to_string(c.id));
    mix_sig(s, std::to_string((long long)c.in));
    mix_sig(s, std::to_string((long long)c.out));
    mix_sig(s, std::to_string((long long)c.start));
    mix_sig(s, std::to_string((long long)c.hold));
    mix_sig(s, std::to_string(int(std::lround(c.speed * 1000))));
    mix_sig(s, std::to_string(c.interp.space));
    mix_sig(s, std::to_string(c.interp.range));
    mix_sig(s, std::to_string(int(std::lround(c.interp.fps * 1000))));
    mix_sig(s, std::to_string(c.interp.field));
    mix_sig(s, std::to_string(c.interp.motion));
    const Grade &g = c.grade;
    mix_sig(s, g.enabled ? "G1" : "G0");
    mix_sig(s, g.lut);
    mix_sig(s, std::to_string(int(std::lround(g.lut_mix * 1000))));
    mix_sig(s, std::to_string(int(std::lround(g.temperature * 10))));
    mix_sig(s, std::to_string(int(std::lround(g.tint * 10))));
    mix_sig(s, std::to_string(int(std::lround(g.contrast * 1000))));
    mix_sig(s, std::to_string(int(std::lround(g.pivot * 1000))));
    mix_sig(s, std::to_string(int(std::lround(g.saturation * 1000))));
    for (int i = 0; i < 4; ++i) {
        mix_sig(s, std::to_string(int(std::lround(g.lift[i] * 1000))));
        mix_sig(s, std::to_string(int(std::lround(g.gamma[i] * 1000))));
        mix_sig(s, std::to_string(int(std::lround(g.gain[i] * 1000))));
        for (const auto &pt : g.curves[i]) {
            mix_sig(s, std::to_string(int(std::lround(pt.first * 1000))));
            mix_sig(s, std::to_string(int(std::lround(pt.second * 1000))));
        }
    }
    for (const auto &e : c.effects) {
        mix_sig(s, e.type);
        mix_sig(s, e.enabled ? "1" : "0");
        for (const auto &kv : e.params) {
            mix_sig(s, kv.first);
            mix_sig(s, std::to_string(int(std::lround(kv.second * 1000))));
        }
    }
    return s;
}

// Text colours offered as swatches (ARGB). LCOS green first.
const std::uint32_t kSwatches[] = {0xff39ff14, 0xff2fb344, 0xffffffff, 0xfff5d76e,
                                   0xffff5c4f, 0xff5ab0ff, 0xff111418, 0xffb388ff};

}  // namespace

Inspector::Inspector(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8), editor_(editor) {
    thumb_dispatch_.connect(sigc::mem_fun(*this, &Inspector::thumbs_ready));
    get_style_context()->add_class("lve-inspector");
    // The pane prefers 250 px. Pages must shrink to that width so controls
    // are not clipped on the right.
    set_size_request(250, -1);
    tabs_.add_item("clip", "Clip", "Size, position, sound and how the clip starts");
    text_tab_ = tabs_.add_item("text", "Text", "The title's words, look and animation");
    tabs_.add_item("effects", "Effects", "Colour, blur and sound effects for this clip");
    colour_tab_ = tabs_.add_item("colour", "Colour", "Interpret footage, LUTs and the colour grade");
    tabs_.set_active("clip");
    tabs_.set_margin_start(10);
    tabs_.set_margin_end(10);
    tabs_.set_margin_top(8);
    tabs_.signal_changed.connect([this](const std::string &id) {
        stack_.set_visible_child(id);
        reveal_page();
    });
    pack_start(tabs_, Gtk::PACK_SHRINK);
    stack_.set_transition_type(theme::animations() ? Gtk::STACK_TRANSITION_TYPE_CROSSFADE
                                                   : Gtk::STACK_TRANSITION_TYPE_NONE);
    stack_.set_transition_duration(120);
    // Each page keeps its own width. A wide Colour page must not force Clip
    // or Effects to be laid out past the inspector's right edge.
    stack_.set_hhomogeneous(false);
    stack_.set_vhomogeneous(false);
    pack_start(stack_, Gtk::PACK_EXPAND_WIDGET);
    build_clip_tab();
    build_text_tab();
    build_effects_tab();
    colour_ = Gtk::manage(new ColourPanel(editor_));
    stack_.add(*scroller(*colour_), "colour");
    editor_.signal_selection.connect([this] { sync(); });
    editor_.signal_changed.connect([this] { sync(); });
    editor_.signal_playhead.connect([this](bool) {
        if (stack_.get_visible_child_name() != "effects")
            sync_anim();
    });
    stack_.property_visible_child_name().signal_changed().connect([this] { sync_gallery(); });
    norm_dispatch_.connect([this] {
        int id = 0;
        double gain = 1;
        {
            std::lock_guard<std::mutex> lk(norm_mutex_);
            id = norm_clip_;
            gain = norm_gain_;
        }
        if (norm_thread_.joinable())
            norm_thread_.join();
        norm_busy_ = false;
        if (!id)
            return;
        editor_.edit("Normalize clip", [id, gain](Project &p) {
            Clip *c = p.clip(id);
            if (!c || !p.editable(id))
                return false;
            if (std::fabs(c->volume - gain) < 1e-4)
                return false;
            c->volume = std::clamp(gain, 0.0, Project::kMaxClipVolume);
            p.touch();
            return true;
        });
    });
    // sync() shows and hides these; keep the window's show_all() off them.
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{
             &clip_empty_, &clip_head_, &clip_info_, &size_card_, &fit_seg_, &xf_grid_, &sound_card_, &volume_, &pan_,
             &voice_track_, &duck_track_, &link_row_,
             &start_card_, &text_empty_, &text_controls_, &speed_card_, &anim_card_}) {
        w->show_all();
        w->set_no_show_all(true);
    }
    text_tab_->set_no_show_all(true);
    colour_tab_->set_no_show_all(true);
    set_simple_mode(simple_interface());
    sync();
}

void Inspector::set_compact(bool on) {
    set_size_request(on ? 200 : 250, -1);
    tabs_.set_margin_start(on ? 4 : 8);
    tabs_.set_margin_end(on ? 4 : 8);
}

void Inspector::set_simple_mode(bool on) {
    simple_ = on;
    if (colour_tab_)
        colour_tab_->set_visible(!on);
    if (on && stack_.get_visible_child_name() == "colour")
        show_page("clip");
}

void Inspector::key_edit(const std::string &prop, const std::string &label,
                         const std::function<bool(Clip &, Micros)> &fn) {
    if (syncing_)
        return;
    const int id = editor_.selected();
    const Clip *c = editor_.project.clip(id);
    if (!c)
        return;
    // Keys go at the playhead, kept inside the clip.
    const Micros t = std::clamp(editor_.project.frame_floor(editor_.playhead()), c->start,
                                std::max(c->start, c->end() - editor_.project.frame_time(1)));
    editor_.edit(label, [&](Project &p) {
        Clip *cl = p.clip(id);
        if (!cl || !p.editable(id) || !fn(*cl, t))
            return false;
        p.touch();
        return true;
    }, label + "#" + prop + std::to_string(id) + "@" + std::to_string(t));
}

void Inspector::build_anim_card() {
    auto &b = anim_card_.body();
    anim_note_.set_xalign(0);
    anim_note_.set_line_wrap(true);
    anim_note_.set_max_width_chars(16);
    anim_note_.get_style_context()->add_class("dim-label");
    anim_note_.set_text("Press \u25c7 to add a keyframe at the playhead. Change the value at another moment and it "
                        "glides between them.");
    b.pack_start(anim_note_, Gtk::PACK_SHRINK);
    auto *grid = Gtk::manage(new Gtk::Grid());
    grid->set_column_spacing(4);
    grid->set_row_spacing(4);
    struct Def {
        const char *prop, *name, *unit;
        double lo, hi, step, factor;
    };
    const Def defs[] = {{"opacity", "Opacity", "%", 0, 100, 1, 100},
                        {"x", "Move X", "px", -8000, 8000, 1, 1},
                        {"y", "Move Y", "px", -8000, 8000, 1, 1},
                        {"scale", "Zoom", "%", 5, 1000, 1, 100},
                        {"volume", "Volume", "%", 0, 400, 1, 100}};
    int row = 0;
    for (const Def &d : defs) {
        KeyRow r;
        r.prop = d.prop;
        r.factor = d.factor;
        r.diamond = Gtk::manage(new Gtk::Button("\u25c7"));
        r.diamond->get_style_context()->add_class("ghost");
        r.diamond->set_relief(Gtk::RELIEF_NONE);
        r.label = Gtk::manage(new Gtk::Label(d.name));
        r.label->set_xalign(0);
        r.label->set_hexpand(true);
        r.value = spin(d.lo, d.hi, d.step, 0);
        r.value->set_width_chars(4);
        r.value->set_max_width_chars(5);
        r.value->set_tooltip_text(std::string(d.name) + " (" + d.unit + ") at the playhead");
        r.label->set_ellipsize(Pango::ELLIPSIZE_END);
        r.label->set_hexpand(true);
        r.prev = Gtk::manage(new Gtk::Button("\u2039"));
        r.next = Gtk::manage(new Gtk::Button("\u203a"));
        r.clear = Gtk::manage(new Gtk::Button("\u00d7"));
        for (Gtk::Button *x : {r.prev, r.next, r.clear}) {
            x->get_style_context()->add_class("ghost");
            x->set_relief(Gtk::RELIEF_NONE);
        }
        r.prev->set_tooltip_text("Go to the previous keyframe");
        r.next->set_tooltip_text("Go to the next keyframe");
        r.clear->set_tooltip_text(std::string("Remove all ") + d.name + " keyframes");
        const std::string prop = d.prop, name = d.name;
        const double factor = d.factor;
        r.diamond->signal_clicked().connect([this, prop, name] {
            const Clip *c = editor_.project.clip(editor_.selected());
            if (!c)
                return;
            const Micros tol = editor_.project.frame_time(1) / 2;
            key_edit(prop, "Keyframe", [prop, tol](Clip &cl, Micros t) {
                if (cl.remove_key(prop, t, tol))
                    return true;
                cl.set_key(prop, t, cl.key_value(prop, t, cl.rest_value(prop)), tol);
                return true;
            });
        });
        r.value->signal_value_changed().connect([this, prop, name, factor, r] {
            const double v = r.value->get_value() / factor;
            const Micros tol = editor_.project.frame_time(1) / 2;
            key_edit(prop, name, [prop, v, tol](Clip &cl, Micros t) {
                if (!cl.has_keys(prop)) {
                    // No keys yet: the value is the clip's resting value.
                    if (prop == "opacity")
                        cl.xf.opacity = v;
                    else if (prop == "volume")
                        cl.volume = v;
                    else
                        cl.set_key(prop, t, v, tol);  // moving or zooming starts animating
                    return true;
                }
                cl.set_key(prop, t, v, tol);
                return true;
            });
        });
        auto jump = [this, prop](int dir) {
            const Clip *c = editor_.project.clip(editor_.selected());
            if (!c || !c->has_keys(prop))
                return;
            const Micros now = editor_.playhead();
            Micros best = -1;
            for (const Key &k : c->keys.at(prop)) {
                const Micros t = c->key_to_timeline(k.t);
                if (t < c->start || t > c->end())
                    continue;
                if (dir > 0 && t > now + 1000 && (best < 0 || t < best))
                    best = t;
                if (dir < 0 && t < now - 1000 && (best < 0 || t > best))
                    best = t;
            }
            if (best >= 0)
                editor_.set_playhead(best);
        };
        r.prev->signal_clicked().connect([jump] { jump(-1); });
        r.next->signal_clicked().connect([jump] { jump(1); });
        r.clear->signal_clicked().connect([this, prop, name] {
            key_edit(prop, "Remove keyframes", [prop](Clip &cl, Micros) { return cl.keys.erase(prop) > 0; });
        });
        for (Gtk::Button *x : {r.prev, r.next, r.clear})
            x->set_size_request(22, -1);
        grid->set_hexpand(true);
        grid->attach(*r.diamond, 0, row, 1, 1);
        grid->attach(*r.label, 1, row, 1, 1);
        grid->attach(*r.value, 2, row, 1, 1);
        grid->attach(*r.prev, 3, row, 1, 1);
        grid->attach(*r.next, 4, row, 1, 1);
        grid->attach(*r.clear, 5, row, 1, 1);
        key_rows_.push_back(r);
        ++row;
    }
    b.pack_start(*grid, Gtk::PACK_SHRINK);
    clip_box_.pack_start(anim_card_, Gtk::PACK_SHRINK);
}

void Inspector::sync_anim() {
    const Project &p = editor_.project;
    const Clip *c = p.clip(editor_.selected());
    if (!c)
        return;
    const bool old = syncing_;
    syncing_ = true;
    const Track *t = p.track_of(c->id);
    const bool audio = t && t->kind == TrackKind::Audio;
    const Micros now = std::clamp(editor_.playhead(), c->start, std::max(c->start, c->end() - 1));
    const Micros tol = p.frame_time(1) / 2;
    bool any = false;
    for (auto &r : key_rows_) {
        const bool fits = r.prop == "volume" ? audio : !audio;
        r.diamond->set_visible(fits);
        r.label->set_visible(fits);
        r.value->set_visible(fits);
        const bool keyed = c->has_keys(r.prop);
        any = any || keyed;
        r.prev->set_visible(fits && keyed);
        r.next->set_visible(fits && keyed);
        r.clear->set_visible(fits && keyed);
        bool on_key = false;
        if (keyed)
            for (const Key &k : c->keys.at(r.prop))
                if (std::llabs(c->key_to_timeline(k.t) - now) <= tol)
                    on_key = true;
        r.diamond->set_label(on_key ? "\u25c6" : "\u25c7");
        r.diamond->set_tooltip_text(on_key ? "Remove the keyframe at the playhead"
                                           : "Add a keyframe at the playhead");
        if (on_key)
            r.diamond->get_style_context()->add_class("lve-key-on");
        else
            r.diamond->get_style_context()->remove_class("lve-key-on");
        r.value->set_value(c->key_value(r.prop, now, c->rest_value(r.prop)) * r.factor);
    }
    anim_note_.set_text(any ? "Values glide between keyframes. Change a value here to set one at the playhead."
                            : "Press \u25c7 to add a keyframe at the playhead. Change the value at another moment "
                              "and it glides between them.");
    syncing_ = old;
}

void Inspector::show_page(const std::string &id) {
    if (id == "text" && text_tab_ && !text_tab_->get_visible())
        return;
    if (id == "colour" && (simple_ || (colour_tab_ && !colour_tab_->get_visible())))
        return;
    tabs_.set_active(id);
    stack_.set_visible_child(id);
    reveal_page();
}

void Inspector::reveal_page() {
    // GtkStack leaves a page that was hidden at realize at 1x1. Switching
    // tabs does not change the inspector's size, so ask GTK to allocate the
    // newly shown page. Only re-show widgets on the current page that sync()
    // left visible; show_all(), or showing another page's children, would
    // reveal cards that are intentionally hidden.
    Gtk::Widget *page = stack_.get_visible_child();
    if (!page)
        return;
    page->show();
    if (auto *bin = dynamic_cast<Gtk::Bin *>(page)) {
        if (Gtk::Widget *child = bin->get_child())
            if (child->get_visible())
                child->show();
    }
    const std::string id = stack_.get_visible_child_name();
    if (id == "clip") {
        for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&clip_head_, &size_card_, &sound_card_, &start_card_,
                                                                  &speed_card_, &anim_card_}) {
            if (w->get_visible())
                w->show();
        }
    } else if (id == "text") {
        if (text_empty_.get_visible())
            text_empty_.show();
        if (text_controls_.get_visible())
            text_controls_.show();
    } else if (id == "effects") {
        if (fx_box_.get_visible())
            fx_box_.show();
    } else if (id == "colour" && colour_) {
        colour_->show();
        for (Gtk::Widget *w : colour_->get_children())
            if (w->get_visible())
                w->show();
    }
    page->queue_resize();
    stack_.queue_resize();
    queue_resize();
    if (get_realized()) {
        if (clip_head_.get_realized())
            clip_head_.check_resize();
        stack_.check_resize();
        check_resize();
    }
}

Gtk::SpinButton *Inspector::spin(double lo, double hi, double step, int digits) {
    auto adj = Gtk::Adjustment::create(lo, lo, hi, step, step * 10, 0);
    auto *s = Gtk::manage(new Gtk::SpinButton(adj, step, digits));
    s->set_numeric(true);
    s->set_width_chars(4);
    return s;
}

void Inspector::queue_title_text() {
    pending_title_ = text_.get_buffer()->get_text();
    pending_title_clip_ = editor_.selected();
    if (title_flush_.connected())
        title_flush_.disconnect();
    title_flush_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &Inspector::flush_title_text), 180);
}

bool Inspector::flush_title_text() {
    title_flush_.disconnect();
    const int id = pending_title_clip_;
    const std::string t = pending_title_;
    pending_title_clip_ = 0;
    if (!id)
        return false;
    editor_.edit("Edit text", [id, t](Project &p) {
        Clip *c = p.clip(id);
        if (!c || !p.editable(id) || c->kind != ClipKind::Text || c->text.text == t)
            return false;
        c->text.text = t;
        const auto nl = t.find('\n');
        c->name = nl == std::string::npos ? t : t.substr(0, nl);
        if (c->name.empty())
            c->name = "Text";
        p.touch();
        return true;
    }, "Edit text#" + std::to_string(id));
    return false;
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
            const bool cancelled = editor_.drag_cancelled();
            editor_.end_drag();
            if (cancelled) {
                // GtkRange already moved its value to the pointer on this
                // release; put it back from the (restored) project.
                syncing_ = true;
                sync();
                syncing_ = false;
            }
            return false;
        },
        false);
}

void Inspector::build_clip_tab() {
    clip_box_.set_border_width(10);

    // Empty state.
    clip_empty_.set_valign(Gtk::ALIGN_CENTER);
    clip_empty_.set_margin_top(40);
    clip_empty_.get_style_context()->add_class("empty-state");
    auto *ei = Gtk::manage(new glyph::Icon("select", 32));
    ei->set_color(0.6, 0.65, 0.72);
    clip_empty_.pack_start(*ei, Gtk::PACK_SHRINK);
    auto *eh = Gtk::manage(new Gtk::Label("Nothing selected"));
    eh->set_ellipsize(Pango::ELLIPSIZE_NONE);
    eh->set_line_wrap(true);
    eh->set_justify(Gtk::JUSTIFY_CENTER);
    eh->get_style_context()->add_class("h2");
    clip_empty_.pack_start(*eh, Gtk::PACK_SHRINK);
    auto *ed = dim_text("Click a clip on the timeline to change its size, sound and how it starts.", true);
    ed->set_justify(Gtk::JUSTIFY_CENTER);
    ed->set_line_wrap(true);
    ed->set_max_width_chars(22);
    clip_empty_.pack_start(*ed, Gtk::PACK_SHRINK);
    clip_box_.pack_start(clip_empty_, Gtk::PACK_SHRINK);

    // Header: kind, name, facts.
    auto *hrow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    kind_icon_ = Gtk::manage(new glyph::Icon("film", 18));
    hrow->pack_start(*kind_icon_, Gtk::PACK_SHRINK);
    clip_kind_.set_xalign(0);
    clip_kind_.get_style_context()->add_class("cap");
    hrow->pack_start(clip_kind_, Gtk::PACK_EXPAND_WIDGET);
    clip_head_.pack_start(*hrow, Gtk::PACK_SHRINK);
    name_.get_style_context()->add_class("name-entry");
    name_.set_can_focus(true);
    name_.property_has_frame() = false;
    name_.set_width_chars(8);
    name_.set_hexpand(true);
    name_.set_tooltip_text("Clip name (shown on the timeline)");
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
    clip_head_.pack_start(name_, Gtk::PACK_EXPAND_WIDGET);
    clip_info_.set_xalign(0);
    clip_info_.set_line_wrap(true);
    clip_info_.set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
    clip_info_.set_width_chars(1);
    clip_info_.set_max_width_chars(18);
    clip_info_.set_hexpand(true);
    clip_info_.get_style_context()->add_class("dim-label");
    clip_head_.pack_start(clip_info_, Gtk::PACK_EXPAND_WIDGET);
    clip_times_.set_xalign(0);
    clip_times_.get_style_context()->add_class("num");
    clip_head_.pack_start(clip_times_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(clip_head_, Gtk::PACK_SHRINK);

    // Size and position.
    auto &sb = size_card_.body();
    fit_seg_.add_item("fit", "Fit", "Show the whole picture; bars fill the rest of the frame if its shape differs");
    fit_seg_.add_item("fill", "Fill", "Cover the whole frame with no bars; the edges that spill over are cut off");
    fit_seg_.add_item("custom", "Custom", "Place and size it yourself (or drag it on the preview)");
    fit_seg_.signal_changed.connect([this](const std::string &id) {
        const bool on = id != "custom";
        const bool fill = id == "fill";
        change(id == "fit" ? "Fit to frame" : fill ? "Fill the frame" : "Free placement", [on, fill](Project &, Clip &c) {
            if (c.fit && !on) {
                c.xf.x = 0;
                c.xf.y = 0;
                c.xf.scale = 1;
            }
            c.fit = on;
            c.fill = on && fill;
        });
    });
    sb.pack_start(fit_seg_, Gtk::PACK_SHRINK);
    x_ = spin(-8000, 8000, 1, 0);
    y_ = spin(-8000, 8000, 1, 0);
    scale_ = spin(1, 800, 1, 0);
    rot_ = spin(-360, 360, 1, 0);
    // Labels above the fields, two per row, so the card fits a narrow panel.
    xf_grid_.set_row_spacing(2);
    xf_grid_.set_column_spacing(10);
    xf_grid_.set_column_homogeneous(true);
    x_->set_hexpand(true);
    y_->set_hexpand(true);
    scale_->set_hexpand(true);
    rot_->set_hexpand(true);
    xf_grid_.attach(*row_label("X"), 0, 0);
    xf_grid_.attach(*row_label("Y"), 1, 0);
    xf_grid_.attach(*x_, 0, 1);
    xf_grid_.attach(*y_, 1, 1);
    xf_grid_.attach(*row_label("Size %"), 0, 2);
    xf_grid_.attach(*row_label("Turn \u00b0"), 1, 2);
    xf_grid_.attach(*scale_, 0, 3);
    xf_grid_.attach(*rot_, 1, 3);
    sb.pack_start(xf_grid_, Gtk::PACK_SHRINK);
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
    bind_drag(opacity_.scale(), "Opacity");
    opacity_.adjustment()->signal_value_changed().connect([this] {
        const double v = opacity_.value() / 100.0;
        change("Opacity", [v](Project &, Clip &c) { c.xf.opacity = v; });
    });
    sb.pack_start(opacity_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(size_card_, Gtk::PACK_SHRINK);

    // Speed: slow and fast motion. The sound keeps its pitch.
    auto &spb = speed_card_.body();
    speed_.add_mark(100);
    bind_drag(speed_.scale(), "Clip speed");
    speed_.adjustment()->signal_value_changed().connect([this] {
        if (syncing_)
            return;
        const int id = editor_.selected();
        const double v = speed_.value() / 100.0;
        auto apply = [id, v](Project &p) { return p.set_speed(id, v); };
        if (editor_.dragging())
            editor_.drag(apply);
        else
            editor_.edit("Clip speed", apply, "Clip speed#" + std::to_string(id));
    });
    spb.pack_start(speed_, Gtk::PACK_SHRINK);
    speed_note_.set_xalign(0);
    speed_note_.set_line_wrap(true);
    speed_note_.set_max_width_chars(16);
    speed_note_.get_style_context()->add_class("dim-label");
    spb.pack_start(speed_note_, Gtk::PACK_SHRINK);
    smooth_.append("0", "Off");
    smooth_.append("1", "Blend");
    smooth_.append("2", "Optical Flow");
    smooth_.set_tooltip_text("Smooth slow motion: fill in missing frames when the clip plays below 100%");
    smooth_.signal_changed().connect([this] {
        if (syncing_)
            return;
        const int v = std::atoi(smooth_.get_active_id().c_str());
        change("Smooth slow motion", [v](Project &, Clip &c) { c.interp.motion = v; });
    });
    auto *smooth_row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
    smooth_row->pack_start(*row_label("Smooth slow motion"), Gtk::PACK_SHRINK);
    smooth_.set_hexpand(true);
    for (Gtk::CellRenderer *cell : smooth_.get_cells())
        if (auto *t = dynamic_cast<Gtk::CellRendererText *>(cell))
            t->property_ellipsize() = Pango::ELLIPSIZE_END;
    smooth_row->pack_start(smooth_, Gtk::PACK_SHRINK);
    spb.pack_start(*smooth_row, Gtk::PACK_SHRINK);
    smooth_note_.set_xalign(0);
    smooth_note_.set_line_wrap(true);
    smooth_note_.set_max_width_chars(18);
    smooth_note_.get_style_context()->add_class("dim-label");
    spb.pack_start(smooth_note_, Gtk::PACK_SHRINK);
    freeze_btn_ = glyph::button("pause", "Hold the frame under the playhead for 2 seconds (F)", "Freeze Frame", "ghost");
    freeze_btn_->signal_clicked().connect([this] { signal_freeze.emit(); });
    spb.pack_start(*freeze_btn_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(speed_card_, Gtk::PACK_SHRINK);
    build_anim_card();

    // Sound.
    auto &ab = sound_card_.body();
    volume_.add_mark(100);
    bind_drag(volume_.scale(), "Clip volume");
    volume_.adjustment()->signal_value_changed().connect([this] {
        const double v = volume_.value() / 100.0;
        change("Clip volume", [v](Project &, Clip &c) { c.volume = v; });
    });
    ab.pack_start(volume_, Gtk::PACK_SHRINK);
    pan_.add_mark(0);
    bind_drag(pan_.scale(), "Clip pan");
    pan_.adjustment()->signal_value_changed().connect([this] {
        const double v = pan_.value() / 100.0;
        change("Clip pan", [v](Project &, Clip &c) { c.pan = std::clamp(v, -1.0, 1.0); });
    });
    ab.pack_start(pan_, Gtk::PACK_SHRINK);
    norm_btn_ = glyph::button("speaker", "Analyse this clip and set its gain so peaks sit near -1 dBFS",
                              "Normalize", "ghost");
    norm_btn_->signal_clicked().connect([this] { normalize_clip(); });
    ab.pack_start(*norm_btn_, Gtk::PACK_SHRINK);
    voice_track_.signal_toggled().connect([this] {
        if (syncing_)
            return;
        const int id = editor_.selected();
        const bool on = voice_track_.get_active();
        editor_.edit("Dialogue track", [id, on](Project &p) {
            Track *t = p.track_of(id);
            if (!t || t->kind != TrackKind::Audio || t->voice == on)
                return false;
            t->voice = on;
            p.touch();
            return true;
        });
    });
    duck_track_.signal_toggled().connect([this] {
        if (syncing_)
            return;
        const int id = editor_.selected();
        const bool on = duck_track_.get_active();
        editor_.edit("Duck track", [id, on](Project &p) {
            Track *t = p.track_of(id);
            if (!t || t->kind != TrackKind::Audio || t->duck == on)
                return false;
            t->duck = on;
            p.touch();
            return true;
        });
    });
    ab.pack_start(voice_track_, Gtk::PACK_SHRINK);
    ab.pack_start(duck_track_, Gtk::PACK_SHRINK);
    auto *li = Gtk::manage(new glyph::Icon("link", 14));
    link_row_.pack_start(*li, Gtk::PACK_SHRINK);
    link_note_.set_xalign(0);
    link_note_.set_line_wrap(true);
    link_note_.set_max_width_chars(16);
    link_note_.get_style_context()->add_class("dim-label");
    link_row_.pack_start(link_note_, Gtk::PACK_EXPAND_WIDGET);
    link_btn_ = glyph::button("unlink", "Linked video and audio move and trim together (Ctrl+L)", "Unlink", "ghost");
    link_btn_->signal_clicked().connect([this] {
        const int id = editor_.selected();
        const Clip *c = editor_.project.clip(id);
        if (!c)
            return;
        const bool on = c->link == 0;
        editor_.edit(on ? "Link" : "Unlink", [id, on](Project &p) {
            const Clip *cl = p.clip(id);
            if (!cl || !p.editable(id))
                return false;
            if (on)
                return cl->pair && p.clip(cl->pair) && p.link(id, cl->pair);
            if (!cl->link)
                return false;
            p.unlink(id);
            return true;
        });
    });
    link_row_.pack_start(*link_btn_, Gtk::PACK_SHRINK);
    ab.pack_start(link_row_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(sound_card_, Gtk::PACK_SHRINK);

    // How the clip starts.
    auto &tb = start_card_.body();
    start_type_.append("cut", "Cut");
    for (int i = 0; i < kTransitionTypes; ++i)
        start_type_.append(transition_key(TransitionType(i)), transition_name(TransitionType(i)));
    start_type_.set_tooltip_text("How this clip takes over from the clip right before it");
    start_type_.set_hexpand(true);
    start_type_.set_size_request(72, -1);
    for (Gtk::CellRenderer *cell : start_type_.get_cells())
        if (auto *t = dynamic_cast<Gtk::CellRendererText *>(cell))
            t->property_ellipsize() = Pango::ELLIPSIZE_END;
    start_type_.signal_changed().connect([this] {
        if (syncing_)
            return;
        const std::string k = start_type_.get_active_id();
        const int id = editor_.selected();
        if (k == "cut") {
            editor_.edit("Remove transition", [id](Project &p) { return p.editable(id) && p.set_transition(id, 0) >= 0; });
            return;
        }
        TransitionType t;
        if (transition_from_key(k, t))
            signal_transition.emit(t);
    });
    tb.pack_start(start_type_, Gtk::PACK_SHRINK);
    auto *srow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    xfade_ = spin(0, 10, 0.1, 1);
    xfade_->set_tooltip_text("Length of the transition in seconds");
    xfade_->signal_value_changed().connect([this] {
        if (syncing_)
            return;
        const int id = editor_.selected();
        const Micros len = Micros(std::lround(xfade_->get_value() * kSecond));
        editor_.edit("Transition length", [id, len](Project &p) { return p.editable(id) && p.set_transition(id, len) >= 0; });
    });
    srow->pack_start(*xfade_, Gtk::PACK_SHRINK);
    srow->pack_start(*row_label("s"), Gtk::PACK_SHRINK);
    tb.pack_start(*srow, Gtk::PACK_SHRINK);
    start_note_.set_xalign(0);
    start_note_.set_line_wrap(true);
    start_note_.set_max_width_chars(22);
    start_note_.get_style_context()->add_class("dim-label");
    tb.pack_start(start_note_, Gtk::PACK_SHRINK);
    clip_box_.pack_start(start_card_, Gtk::PACK_SHRINK);

    stack_.add(*scroller(clip_box_), "clip");
}

void Inspector::build_text_tab() {
    text_box_.set_border_width(10);
    text_empty_.set_text("Select a title on the timeline, or add one from Titles in the media bin.");
    text_empty_.set_line_wrap(true);
    text_empty_.set_max_width_chars(16);
    text_empty_.get_style_context()->add_class("dim-label");
    text_box_.pack_start(text_empty_, Gtk::PACK_SHRINK);

    auto &tc = text_controls_;
    // Words.
    auto *words = Gtk::manage(new Card("Words"));
    auto *tf = Gtk::manage(new Gtk::Frame());
    tf->get_style_context()->add_class("text-frame");
    text_.set_wrap_mode(Gtk::WRAP_WORD_CHAR);
    text_.set_size_request(-1, 64);
    text_.set_border_width(6);
    tf->add(text_);
    words->body().pack_start(*tf, Gtk::PACK_SHRINK);
    auto *tip = dim_text("First line is the title, next lines the subtitle. Tip: double-click the title on the preview to type there.", true);
    tip->set_max_width_chars(16);
    words->body().pack_start(*tip, Gtk::PACK_SHRINK);
    text_.get_buffer()->signal_changed().connect([this] {
        if (syncing_)
            return;
        queue_title_text();
    });
    text_.signal_focus_out_event().connect([this](GdkEventFocus *) {
        flush_title_text();
        return false;
    });
    tc.pack_start(*words, Gtk::PACK_SHRINK);
    words_card_ = words;
    // Captions take their look from the captions track.
    auto *caption_tip = dim_text("All captions share one style and sit centred at the bottom (or top) of the picture. "
                                 "Each line shows as typed; long lines wrap.",
                                 true);
    caption_tip->set_max_width_chars(16);
    caption_card_.body().pack_start(*caption_tip, Gtk::PACK_SHRINK);
    auto *cs = glyph::button("title", "Font, size, colours and position for every caption", "Caption Style\u2026", "ghost");
    cs->signal_clicked().connect([this] { signal_caption_style.emit(); });
    caption_card_.body().pack_start(*cs, Gtk::PACK_SHRINK);
    tc.pack_start(caption_card_, Gtk::PACK_SHRINK);

    // Look presets and colour swatches.
    auto *look = Gtk::manage(new Card("Look"));
    auto *lf = Gtk::manage(new Gtk::FlowBox());
    lf->set_selection_mode(Gtk::SELECTION_NONE);
    lf->set_max_children_per_line(2);
    lf->set_min_children_per_line(2);
    lf->set_homogeneous(true);
    lf->set_column_spacing(6);
    lf->set_row_spacing(6);
    for (const auto &lk : ui::title_looks()) {
        auto *b = Gtk::manage(new Gtk::Button(lk.name));
        b->get_style_context()->add_class("preset-chip");
        b->set_hexpand(true);
        if (auto *lab = dynamic_cast<Gtk::Label *>(b->get_child()))
            lab->set_ellipsize(Pango::ELLIPSIZE_END);
        auto apply = lk.apply;
        const std::string n = lk.name;
        b->signal_clicked().connect([this, apply, n] { change("Look: " + n, [apply](Project &, Clip &c) { apply(c.text); }, false); });
        lf->add(*b);
    }
    look->body().pack_start(*lf, Gtk::PACK_SHRINK);
    look->body().pack_start(*cap_label("TEXT COLOUR"), Gtk::PACK_SHRINK);
    auto *sw = Gtk::manage(new Gtk::FlowBox());
    sw->set_selection_mode(Gtk::SELECTION_NONE);
    sw->set_min_children_per_line(4);
    sw->set_max_children_per_line(4);
    sw->set_column_spacing(4);
    sw->set_row_spacing(4);
    sw->set_homogeneous(false);
    for (std::uint32_t argb : kSwatches) {
        auto *b = Gtk::manage(new Gtk::Button());
        b->get_style_context()->add_class("swatch");
        b->set_size_request(22, 22);
        auto *da = Gtk::manage(new Gtk::DrawingArea());
        da->set_size_request(18, 18);
        da->signal_draw().connect([argb](const Cairo::RefPtr<Cairo::Context> &cr) {
            cr->arc(9, 9, 8, 0, 2 * M_PI);
            cr->set_source_rgb(((argb >> 16) & 255) / 255.0, ((argb >> 8) & 255) / 255.0, (argb & 255) / 255.0);
            cr->fill_preserve();
            cr->set_source_rgba(1, 1, 1, 0.3);
            cr->set_line_width(1);
            cr->stroke();
            return true;
        });
        b->add(*da);
        char tip[32];
        std::snprintf(tip, sizeof tip, "#%06x", unsigned(argb & 0xffffff));
        b->set_tooltip_text(argb == 0xff39ff14 ? "LCOS green" : argb == 0xff2fb344 ? "LCOS green (soft)" : tip);
        b->signal_clicked().connect([this, argb] { change("Text colour", [argb](Project &, Clip &c) { c.text.color = argb; }); });
        sw->add(*b);
    }
    color_.set_use_alpha(true);
    color_.set_tooltip_text("Any colour");
    look->body().pack_start(*sw, Gtk::PACK_SHRINK);
    look->body().pack_start(color_, Gtk::PACK_SHRINK);
    color_.set_halign(Gtk::ALIGN_START);
    color_.signal_color_set().connect([this] {
        const auto v = from_rgba(color_.get_rgba());
        change("Text colour", [v](Project &, Clip &c) { c.text.color = v; });
    });
    tc.pack_start(*look, Gtk::PACK_SHRINK);

    // Font.
    auto *fontc = Gtk::manage(new Card("Font"));
    {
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
    font_.set_hexpand(true);
    for (Gtk::CellRenderer *cell : font_.get_cells())
        if (auto *t = dynamic_cast<Gtk::CellRendererText *>(cell))
            t->property_ellipsize() = Pango::ELLIPSIZE_END;
    font_.signal_changed().connect([this] {
        const std::string f = font_.get_active_id();
        if (!f.empty())
            change("Font", [f](Project &, Clip &c) { c.text.font = f; });
    });
    fontc->body().pack_start(font_, Gtk::PACK_SHRINK);
    auto *frow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    size_ = spin(8, 400, 1, 0);
    size_->set_tooltip_text("Text size");
    size_->signal_value_changed().connect([this] {
        const double v = size_->get_value();
        change("Text size", [v](Project &, Clip &c) { c.text.size = v; });
    });
    bold_.set_label("B");
    bold_.set_tooltip_text("Bold");
    bold_.get_style_context()->add_class("tbtn");
    italic_.set_label("I");
    italic_.set_tooltip_text("Italic");
    italic_.get_style_context()->add_class("tbtn");
    bold_.signal_toggled().connect([this] {
        const bool v = bold_.get_active();
        change("Bold", [v](Project &, Clip &c) { c.text.bold = v; });
    });
    italic_.signal_toggled().connect([this] {
        const bool v = italic_.get_active();
        change("Italic", [v](Project &, Clip &c) { c.text.italic = v; });
    });
    align_.add_item("0", "Left", "Align left");
    align_.add_item("1", "Centre", "Centre");
    align_.add_item("2", "Right", "Align right");
    align_.signal_changed.connect([this](const std::string &id) {
        const int v = std::atoi(id.c_str());
        change("Align text", [v](Project &, Clip &c) { c.text.align = v; });
    });
    frow->pack_start(*size_, Gtk::PACK_SHRINK);
    frow->pack_start(bold_, Gtk::PACK_SHRINK);
    frow->pack_start(italic_, Gtk::PACK_SHRINK);
    fontc->body().pack_start(*frow, Gtk::PACK_SHRINK);
    // Alignment on its own row so the card fits a narrow panel.
    align_.set_halign(Gtk::ALIGN_START);
    fontc->body().pack_start(align_, Gtk::PACK_SHRINK);
    tc.pack_start(*fontc, Gtk::PACK_SHRINK);

    // Fine style (collapsed: the looks cover most needs).
    auto *style = Gtk::manage(new Card("Outline, box and bar", true));
    auto *g = Gtk::manage(new Gtk::Grid());
    g->set_row_spacing(6);
    g->set_column_spacing(8);
    outline_.set_use_alpha(true);
    box_color_.set_use_alpha(true);
    accent_.set_use_alpha(false);
    outline_w_ = spin(0, 40, 0.5, 1);
    pad_ = spin(0, 200, 1, 0);
    // Two columns (name, control) so the card fits a narrow panel.
    outline_.set_halign(Gtk::ALIGN_START);
    box_color_.set_halign(Gtk::ALIGN_START);
    accent_.set_halign(Gtk::ALIGN_START);
    g->attach(*row_label("Outline"), 0, 0);
    g->attach(outline_, 1, 0);
    g->attach(*row_label("Outline width"), 0, 1);
    g->attach(*outline_w_, 1, 1);
    g->attach(shadow_, 0, 2, 2, 1);
    g->attach(box_, 0, 3);
    g->attach(box_color_, 1, 3);
    g->attach(accent_on_, 0, 4);
    g->attach(accent_, 1, 4);
    g->attach(*row_label("Padding"), 0, 5);
    g->attach(*pad_, 1, 5);
    style->body().pack_start(*g, Gtk::PACK_SHRINK);
    style->set_expanded(false);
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
    tc.pack_start(*style, Gtk::PACK_SHRINK);

    // Position.
    auto *pos = Gtk::manage(new Card("Position"));
    position_.append("custom", "Where I dragged it");
    position_.append("lower", "Lower third");
    position_.append("centre", "Centre");
    position_.append("top", "Top");
    position_.append("bottom", "Bottom centre");
    position_.set_hexpand(true);
    for (Gtk::CellRenderer *cell : position_.get_cells())
        if (auto *t = dynamic_cast<Gtk::CellRendererText *>(cell))
            t->property_ellipsize() = Pango::ELLIPSIZE_END;
    position_.signal_changed().connect([this] {
        const std::string id = position_.get_active_id();
        if (id.empty() || id == "custom" || syncing_)
            return;
        change("Text position", [id](Project &p, Clip &c) {
            int w = 0, h = 0;
            text_size(framed_text(c.text, p.width), c.xf.scale, w, h);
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
    pos->body().pack_start(position_, Gtk::PACK_SHRINK);
    // One field per row so X and Y fit the inspector, including at 1280x800.
    tx_ = spin(-8000, 8000, 1, 0);
    ty_ = spin(-8000, 8000, 1, 0);
    tx_->set_hexpand(true);
    ty_->set_hexpand(true);
    auto *xrow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    auto *yrow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    xrow->pack_start(*row_label("X"), Gtk::PACK_SHRINK);
    xrow->pack_start(*tx_, Gtk::PACK_EXPAND_WIDGET);
    yrow->pack_start(*row_label("Y"), Gtk::PACK_SHRINK);
    yrow->pack_start(*ty_, Gtk::PACK_EXPAND_WIDGET);
    tx_->signal_value_changed().connect([this] {
        const double v = tx_->get_value();
        change("Move text", [v](Project &, Clip &c) { c.xf.x = v; });
    });
    ty_->signal_value_changed().connect([this] {
        const double v = ty_->get_value();
        change("Move text", [v](Project &, Clip &c) { c.xf.y = v; });
    });
    pos->body().pack_start(*xrow, Gtk::PACK_SHRINK);
    pos->body().pack_start(*yrow, Gtk::PACK_SHRINK);
    tc.pack_start(*pos, Gtk::PACK_SHRINK);

    // Animate.
    auto *anim = Gtk::manage(new Card("Animate"));
    auto *arow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    for (int i = 0; i < 5; ++i) {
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
    anim_in_.set_hexpand(true);
    anim_out_.set_hexpand(true);
    for (Gtk::ComboBoxText *cb : {&anim_in_, &anim_out_})
        for (Gtk::CellRenderer *cell : cb->get_cells())
            if (auto *t = dynamic_cast<Gtk::CellRendererText *>(cell))
                t->property_ellipsize() = Pango::ELLIPSIZE_END;
    auto *orow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    orow->pack_start(*row_label("Out"), Gtk::PACK_SHRINK);
    orow->pack_start(anim_out_, Gtk::PACK_EXPAND_WIDGET);
    anim->body().pack_start(*arow, Gtk::PACK_SHRINK);
    anim->body().pack_start(*orow, Gtk::PACK_SHRINK);
    tc.pack_start(*anim, Gtk::PACK_SHRINK);

    text_box_.pack_start(text_controls_, Gtk::PACK_SHRINK);
    stack_.add(*scroller(text_box_), "text");
}

void Inspector::build_effects_tab() {
    fx_box_.set_border_width(8);
    auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    fx_title_.set_xalign(0);
    fx_title_.set_ellipsize(Pango::ELLIPSIZE_END);
    fx_title_.get_style_context()->add_class("h2");
    row->pack_start(fx_title_, Gtk::PACK_EXPAND_WIDGET);
    fx_box_.pack_start(*row, Gtk::PACK_SHRINK);
    compare_ = glyph::toggle("compare", "Before / After: show the picture without effects on the left of the preview",
                             "Before / After", "tbtn");
    compare_->signal_toggled().connect([this] { signal_compare.emit(compare_->get_active()); });
    compare_->set_halign(Gtk::ALIGN_END);
    fx_box_.pack_start(*compare_, Gtk::PACK_SHRINK);
    fx_box_.pack_start(*cap_label("ADD AN EFFECT"), Gtk::PACK_SHRINK);
    gallery_.set_selection_mode(Gtk::SELECTION_NONE);
    gallery_.set_homogeneous(true);
    gallery_.set_min_children_per_line(2);
    gallery_.set_max_children_per_line(2);
    gallery_.set_row_spacing(8);
    gallery_.set_column_spacing(6);
    gallery_.get_style_context()->add_class("fx-gallery");
    fx_box_.pack_start(gallery_, Gtk::PACK_SHRINK);
    fx_box_.pack_start(*cap_label("ON THIS CLIP"), Gtk::PACK_SHRINK);
    fx_box_.pack_start(fx_list_, Gtk::PACK_SHRINK);
    stack_.add(*scroller(fx_box_), "effects");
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
    if (pending_title_clip_ && pending_title_clip_ != editor_.selected())
        flush_title_text();
    syncing_ = true;
    const int id = editor_.selected();
    const Project &p = editor_.project;
    const Clip *c = p.clip(id);
    const Track *t = c ? p.track_of(id) : nullptr;
    const bool any = c != nullptr;
    const bool locked = t && t->locked;
    clip_empty_.set_visible(!any);
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&clip_head_, &size_card_, &sound_card_, &start_card_, &speed_card_, &anim_card_})
        w->set_visible(any);
    if (any) {
        const bool audio = t->kind == TrackKind::Audio;
        const char *kind = c->kind == ClipKind::Text    ? "TITLE"
                           : c->kind == ClipKind::Image ? "PICTURE"
                           : audio                      ? "AUDIO"
                                                        : "VIDEO";
        kind_icon_->set(c->kind == ClipKind::Text    ? "title"
                        : c->kind == ClipKind::Image ? "image"
                        : audio                      ? "music"
                                                     : "film");
        clip_kind_.set_text(std::string(kind) + "  \u00b7  " + t->name + (locked ? "  \u00b7  locked" : ""));
        if (name_.get_text() != c->name && !name_.has_focus())
            name_.set_text(c->name);
        std::string info;
        if (lve::is_sequence_path(c->path)) {
            info = "Nested sequence \u201c" + p.sequence_title(lve::sequence_of(c->path)) +
                   "\u201d: pick it in the sequence list to edit it";
        } else if (const MediaItem *m = p.media_item(c->path)) {
            if (m->width)
                info += std::to_string(m->width) + "\u00d7" + std::to_string(m->height);
            if (m->fps > 0)
                info += (info.empty() ? "" : "  \u00b7  ") + Glib::ustring::format(std::fixed, std::setprecision(2), m->fps) + " fps";
            if (!m->codecs.empty())
                info += (info.empty() ? "" : "\n") + m->codecs;
            if (!Glib::file_test(c->path, Glib::FILE_TEST_EXISTS))
                info += "\nMedia offline: " + c->path;
        } else if (!c->path.empty() && !Glib::file_test(c->path, Glib::FILE_TEST_EXISTS)) {
            info = "Media offline: " + c->path;
        }
        clip_info_.set_text(info);
        clip_info_.set_visible(!info.empty());
        const double fps = p.fps();
        // Two short lines: HH:MM:SS:FF is longer than the old m:ss.ff, and one
        // line made the inspector (and the window) too wide for 1366 px.
        clip_times_.set_text("Starts " + format_time(c->start, fps) + "\nLength " + format_time(c->duration(), fps));

        const bool caption = t->captions;
        size_card_.set_visible(!audio && !caption);
        const bool text = c->kind == ClipKind::Text;
        fit_seg_.set_visible(!text);
        fit_seg_.set_active(c->fit && !text ? (c->fill ? "fill" : "fit") : "custom");
        xf_grid_.set_visible(!c->fit || text);
        x_->set_value(c->xf.x);
        y_->set_value(c->xf.y);
        scale_->set_value(c->xf.scale * 100);
        rot_->set_value(c->xf.rotation);
        opacity_.set_value(c->xf.opacity * 100);

        anim_card_.set_visible(!caption);
        sync_anim();
        // Animated opacity / volume: the plain controls would only change
        // the resting value nobody sees; point at the Animate card instead.
        opacity_.set_sensitive(!c->has_keys("opacity"));
        volume_.set_sensitive(!c->has_keys("volume"));
        const bool timed = c->kind == ClipKind::Media;
        speed_card_.set_visible(timed);
        speed_.set_visible(c->hold == 0);
        speed_.set_value(c->speed * 100);
        if (c->hold > 0)
            speed_note_.set_text("Freeze frame: drag its edges to hold it longer or shorter.");
        else if (c->speed != 1.0)
            speed_note_.set_text(c->link ? "Its sound plays at the same speed and keeps its pitch."
                                         : "The sound keeps its pitch.");
        else
            speed_note_.set_text("Slow or fast motion. The sound keeps its pitch.");
        smooth_.set_visible(c->hold == 0);
        smooth_.set_active_id(std::to_string(c->interp.motion));
        if (c->hold == 0 && c->speed < 0.999) {
            smooth_note_.set_visible(true);
            smooth_note_.set_text(c->interp.motion == 2
                                      ? "Optical Flow makes new frames from the motion. Slow; export renders it first."
                                  : c->interp.motion == 1
                                      ? "Blend mixes neighbouring frames so slow motion looks smoother."
                                      : "Below 100% the picture can look jumpy. Blend or Optical Flow fills in frames.");
        } else {
            smooth_note_.set_visible(false);
        }
        freeze_btn_->set_visible(!audio && c->hold == 0);

        // Sound: audio clips, and video clips' linked audio is its own clip.
        const bool can_link = c->link != 0 || (c->pair && p.clip(c->pair));
        // Audio clips: volume and link. Video with sound: just the link line.
        sound_card_.set_visible(audio || (c->kind == ClipKind::Media && can_link));
        volume_.set_visible(audio);
        volume_.set_value(c->volume * 100);
        pan_.set_visible(audio);
        pan_.set_value(c->pan * 100);
        if (norm_btn_)
            norm_btn_->set_visible(audio);
        voice_track_.set_visible(audio);
        duck_track_.set_visible(audio);
        if (t) {
            voice_track_.set_active(t->voice);
            duck_track_.set_active(t->duck);
        }
        link_row_.set_visible(c->kind == ClipKind::Media && can_link);
        link_note_.set_text(c->link ? "Moves and trims with its video" : "Not linked: moves on its own");
        glyph::set_button_glyph(*link_btn_, c->link ? "unlink" : "link");
        for (auto *ch : static_cast<Gtk::Box *>(link_btn_->get_child())->get_children())
            if (auto *l = dynamic_cast<Gtk::Label *>(ch))
                l->set_text(c->link ? "Unlink" : "Link");

        const Clip *prev = p.previous_adjacent(id);
        start_card_.set_sensitive(prev != nullptr && !locked);
        start_type_.set_active_id(c->transition > 0 && prev ? transition_key(c->transition_type) : "cut");
        xfade_->set_value(double(c->transition) / kSecond);
        xfade_->set_sensitive(c->transition > 0);
        start_note_.set_text(prev ? "From \u201c" + prev->name + "\u201d"
                                  : "Put this clip right after another one to use a transition.");
        for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&name_, &size_card_, &speed_card_, &anim_card_, &sound_card_})
            w->set_sensitive(!locked);
    }

    const bool text = c && c->kind == ClipKind::Text;
    text_tab_->set_visible(text);
    if (colour_tab_)
        colour_tab_->set_visible(!simple_);
    if (!text && stack_.get_visible_child_name() == "text")
        show_page("clip");
    if (simple_ && stack_.get_visible_child_name() == "colour")
        show_page("clip");
    text_empty_.set_visible(!text);
    text_controls_.set_visible(text);
    if (text) {
        text_controls_.set_sensitive(!locked);
        const bool caption = p.track_of(id)->captions;
        for (Gtk::Widget *w : text_controls_.get_children())
            w->set_visible(w == words_card_ ? true : w == &caption_card_ ? caption : !caption);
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
        align_.set_active(std::to_string(std::clamp(s.align, 0, 2)));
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
    sync_gallery();
    reveal_page();
}

void Inspector::sync_gallery() {
    // The gallery: one tile per effect that suits the clip. Picture effects
    // get a preview of the clip at the playhead, rendered a tile at a time
    // while idle and only while the Effects tab is showing.
    const int id = editor_.selected();
    const Project &p = editor_.project;
    const Clip *c = p.clip(id);
    const Track *t = c ? p.track_of(id) : nullptr;
    const bool audio = t && t->kind == TrackKind::Audio;
    std::string sig = std::to_string(id) + (audio ? "A" : "V");
    if (c)
        for (const auto &e : c->effects)
            sig += "|" + e.type;
    if (sig != gallery_sig_) {
        gallery_sig_ = sig;
        for (auto *w : gallery_.get_children())
            gallery_.remove(*w);
        thumbs_.clear();
        if (c) {
            for (const auto &info : effect_catalog()) {
                // The old Volume (dB) effect is the clip's Volume now.
                if (info.audio != audio || info.type == "volume")
                    continue;
                auto *ev = Gtk::manage(new Gtk::Button());
                ev->get_style_context()->add_class("fx-tile");
                ev->set_relief(Gtk::RELIEF_NONE);
                auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 3));
                Gtk::Image *img = nullptr;
                if (!audio) {
                    img = Gtk::manage(new Gtk::Image());
                    img->set_size_request(kThumbW, kThumbW * 9 / 16);
                    box->pack_start(*img, Gtk::PACK_SHRINK);
                } else {
                    box->pack_start(*Gtk::manage(new glyph::Icon("speaker", 18)), Gtk::PACK_SHRINK);
                }
                auto *l = Gtk::manage(new Gtk::Label(info.name));
                l->set_ellipsize(Pango::ELLIPSIZE_END);
                l->set_max_width_chars(10);
                l->get_style_context()->add_class("tile-name");
                box->pack_start(*l, Gtk::PACK_SHRINK);
                ev->add(*box);
                const bool have = c->effect(info.type) != nullptr;
                ev->set_sensitive(!have && !(t && t->locked));
                ev->set_tooltip_text(have ? info.name + " is already on this clip" : "Add " + info.name);
                const std::string type = info.type;
                ev->signal_clicked().connect([this, type] {
                    auto alive = alive_;
                    Glib::signal_idle().connect_once([this, alive, type] {
                        if (alive && *alive)
                            add_effect(type);
                    });
                });
                gallery_.add(*ev);
                if (img)
                    thumbs_.push_back({info.type, img});
            }
        }
        gallery_.show_all();
        thumb_next_ = 0;
    }
    if (!c || audio || stack_.get_visible_child_name() != "effects")
        return;
    thumb_next_ = 0;
    if (!thumb_idle_.connected())
        thumb_idle_ = Glib::signal_idle().connect(sigc::mem_fun(*this, &Inspector::render_next_thumb), Glib::PRIORITY_LOW);
}

bool Inspector::render_next_thumb() {
    const int id = editor_.selected();
    const Project &p = editor_.project;
    const Clip *c = p.clip(id);
    if (!c || thumbs_.empty() || stack_.get_visible_child_name() != "effects")
        return false;
    // One stable frame per clip (in-point / mid), not the playhead, so
    // scrubbing with the Effects tab open does not re-render the gallery.
    const Micros at = c->start + std::min<Micros>(c->duration() / 2, kSecond / 4);
    ThumbJob job;
    for (const Thumb &th : thumbs_) {
        Micros t = at;
        if (th.type == "fade")  // the start and end are black; show it part way in
            t = c->start + std::min<Micros>(c->duration() / 2, kSecond / 4);
        const std::string key = thumb_clip_sig(*c) + "|" + th.type;
        if (auto *hit = thumb_cache_.get(key)) {
            if (*hit)
                th.image->set((*hit)->scale_simple(
                    kThumbW, std::max(1, kThumbW * (*hit)->get_height() / (*hit)->get_width()), Gdk::INTERP_BILINEAR));
            continue;
        }
        job.items.push_back(ThumbItem{th.type, key, t});
    }
    if (job.items.empty())
        return false;
    job.project = p;
    for (auto &tr : job.project.tracks)
        tr.clips.erase(std::remove_if(tr.clips.begin(), tr.clips.end(), [id](const Clip &x) { return x.id != id; }),
                       tr.clips.end());
    if (Clip *qc = job.project.clip(id)) {
        // Keep grade, speed, interpret, trim and the clip's effect settings;
        // the worker swaps in one effect at a time for the gallery tile.
        if (qc->kind != ClipKind::Text) {
            qc->fit = true;
            qc->xf.opacity = 1;
        }
        qc->transition = 0;
    }
    job.clip = id;
    {
        std::lock_guard<std::mutex> lock(thumb_mutex_);
        job.gen = ++thumb_gen_;
        thumb_job_ = std::move(job);  // a newer request replaces one not started
    }
    if (!thumb_thread_.joinable())
        thumb_thread_ = std::thread([this] { thumb_worker(); });
    thumb_cv_.notify_all();
    return false;
}

void Inspector::thumb_worker() {
    for (;;) {
        ThumbJob job;
        {
            std::unique_lock<std::mutex> lock(thumb_mutex_);
            thumb_cv_.wait(lock, [&] { return thumb_quit_ || thumb_job_.has_value(); });
            if (thumb_quit_)
                return;
            job = std::move(*thumb_job_);
            thumb_job_.reset();
        }
        try {
            CompositorOptions o;
            o.scale = job.project.width > 0 ? std::min(1.0, double(kThumbW * 2) / job.project.width) : 1.0;
            o.out_format = AV_PIX_FMT_RGBA;
            o.fast_scaling = true;
            o.preview = true;
            o.ram_grade = true;  // bake the clip grade into the gallery picture
            o.frame_cache_mb = 0;
            // One compositor: the clip's frame is decoded once and stays
            // while each effect in turn is rendered over it.
            Compositor comp(job.project, o);
            std::vector<Effect> applied;
            if (Clip *qc = job.project.clip(job.clip))
                applied = qc->effects;
            for (const auto &item : job.items) {
                {
                    std::lock_guard<std::mutex> lock(thumb_mutex_);
                    if (thumb_quit_ || job.gen != thumb_gen_)
                        break;  // the selection moved on
                }
                if (Clip *qc = job.project.clip(job.clip)) {
                    Effect use = make_effect(item.type);
                    for (const auto &e : applied)
                        if (e.type == item.type)
                            use = e;
                    qc->effects.clear();
                    qc->effects.push_back(use);
                }
                job.project.touch();
                FramePtr f = comp.render(item.t);
                ThumbDone d;
                d.gen = job.gen;
                d.type = item.type;
                d.key = item.key;
                if (f && f->width > 0) {
                    d.w = f->width;
                    d.h = f->height;
                    d.rgba.resize(std::size_t(d.w) * d.h * 4);
                    for (int y = 0; y < d.h; ++y)
                        std::memcpy(d.rgba.data() + std::size_t(y) * d.w * 4, f->data[0] + std::ptrdiff_t(y) * f->linesize[0],
                                    std::size_t(d.w) * 4);
                }
                {
                    std::lock_guard<std::mutex> lock(thumb_mutex_);
                    thumb_done_.push_back(std::move(d));
                }
                thumb_dispatch_.emit();
            }
        } catch (const std::exception &) {
        }
    }
}

void Inspector::thumbs_ready() {
    std::vector<ThumbDone> done;
    std::uint64_t gen;
    {
        std::lock_guard<std::mutex> lock(thumb_mutex_);
        done.swap(thumb_done_);
        gen = thumb_gen_;
    }
    for (auto &d : done) {
        Glib::RefPtr<Gdk::Pixbuf> pb;
        if (d.w > 0) {
            pb = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB, true, 8, d.w, d.h);
            for (int y = 0; y < d.h; ++y)
                std::memcpy(pb->get_pixels() + std::ptrdiff_t(y) * pb->get_rowstride(),
                            d.rgba.data() + std::size_t(y) * d.w * 4, std::size_t(d.w) * 4);
        }
        thumb_cache_.put(d.key, pb);
        if (d.gen != gen || !pb)
            continue;
        for (const Thumb &th : thumbs_)
            if (th.type == d.type && th.image)
                th.image->set(pb->scale_simple(kThumbW, std::max(1, kThumbW * pb->get_height() / pb->get_width()),
                                               Gdk::INTERP_BILINEAR));
    }
}

Inspector::~Inspector() {
    if (alive_)
        *alive_ = false;
    title_flush_.disconnect();
    thumb_idle_.disconnect();
    {
        std::lock_guard<std::mutex> lock(thumb_mutex_);
        thumb_quit_ = true;
    }
    thumb_cv_.notify_all();
    if (thumb_thread_.joinable())
        thumb_thread_.join();
    if (norm_thread_.joinable())
        norm_thread_.join();
}

void Inspector::normalize_clip() {
    const int id = editor_.selected();
    const Clip *c = editor_.project.clip(id);
    if (!c || !editor_.project.editable(id) || c->path.empty())
        return;
    if (norm_busy_)
        return;
    if (norm_thread_.joinable())
        norm_thread_.join();
    norm_busy_ = true;
    Clip copy = *c;
    norm_thread_ = std::thread([this, copy, id] {
        const double peak = clip_audio_peak(copy);
        const double gain = normalize_gain_for_peak(peak);
        {
            std::lock_guard<std::mutex> lk(norm_mutex_);
            norm_clip_ = id;
            norm_gain_ = gain;
        }
        norm_dispatch_.emit();
    });
}

void Inspector::sync_effects() {
    const int id = editor_.selected();
    const Project &p = editor_.project;
    const Clip *c = p.clip(id);
    const Track *t = c ? p.track_of(id) : nullptr;

    // Rebuild the cards only when the list itself changed; slider values
    // update in place, so a drag is not interrupted.
    std::string sig = std::to_string(id) + (t && t->locked ? "L" : "");
    if (c)
        for (const auto &e : c->effects)
            sig += "|" + e.type;
    if (sig == effects_sig_) {
        for (std::size_t i = 0; c && i < fx_cards_.size() && i < c->effects.size(); ++i) {
            auto &fc = fx_cards_[i];
            if (fc.eye)
                fc.eye->set_active(c->effects[i].enabled);
            for (auto &[key, s] : fc.sliders)
                if (!s->scale().has_grab())
                    s->set_value(effect_value(c->effects[i], key));
        }
        return;
    }
    effects_sig_ = sig;
    fx_cards_.clear();
    for (auto *w : fx_list_.get_children()) {
        fx_list_.remove(*w);
        delete w;
    }
    if (!c) {
        fx_title_.set_text("No clip selected");
        return;
    }
    fx_title_.set_text(c->name);
    if (c->effects.empty()) {
        auto *l = new Gtk::Label("No effects yet. Click one above to add it.");
        l->set_xalign(0);
        l->set_line_wrap(true);
        l->set_max_width_chars(30);
        l->get_style_context()->add_class("dim-label");
        fx_list_.pack_start(*l, Gtk::PACK_SHRINK);
    }
    for (std::size_t i = 0; i < c->effects.size(); ++i) {
        const Effect &e = c->effects[i];
        const EffectInfo *info = effect_info(e.type);
        if (!info)
            continue;
        auto *card = new Card(info->name, true);
        FxCard fc;
        fc.type = e.type;
        fc.eye = card->add_eye("Turn this effect on or off");
        fc.eye->set_active(e.enabled);
        glyph::set_button_glyph(*fc.eye, e.enabled ? "eye" : "eyeoff");
        auto *reset = glyph::button("undo", "Reset to the defaults");
        auto *rm = glyph::button("trash", "Remove effect");
        card->header_end().pack_start(*reset, Gtk::PACK_SHRINK);
        card->header_end().pack_start(*rm, Gtk::PACK_SHRINK);
        const std::string type = e.type;
        auto *eye = fc.eye;
        eye->signal_toggled().connect([this, type, eye] {
            if (syncing_)
                return;
            const bool on = eye->get_active();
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
            auto alive = alive_;
            Glib::signal_idle().connect_once([this, alive, type] {
                if (!alive || !*alive)
                    return;
                change("Remove effect", [type](Project &, Clip &cl) {
                    cl.effects.erase(std::remove_if(cl.effects.begin(), cl.effects.end(),
                                                    [&](const Effect &x) { return x.type == type; }),
                                     cl.effects.end());
                });
            });
        });
        for (const auto &prm : info->params) {
            auto *s = Gtk::manage(new NumberSlider(prm.label, prm.min, prm.max, prm.step, prm.digits, prm.unit));
            s->set_value(effect_value(e, prm.key));
            if (prm.def > prm.min && prm.def < prm.max)
                s->add_mark(prm.def);
            bind_drag(s->scale(), info->name);
            const std::string key = prm.key;
            s->adjustment()->signal_value_changed().connect([this, type, key, s] {
                if (syncing_)
                    return;
                const double v = s->value();
                change("Effect", [type, key, v](Project &, Clip &cl) {
                    for (auto &x : cl.effects)
                        if (x.type == type)
                            x.params[key] = v;
                });
            });
            card->body().pack_start(*s, Gtk::PACK_SHRINK);
            fc.sliders.push_back({key, s});
        }
        if (e.type == "chroma") {
            auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
            auto *green = Gtk::manage(new Gtk::Button("Green"));
            auto *blue = Gtk::manage(new Gtk::Button("Blue"));
            auto *pick = Gtk::manage(new Gtk::ColorButton());
            Gdk::RGBA rgba;
            rgba.set_rgba(effect_value(e, "r") / 255.0, effect_value(e, "g") / 255.0, effect_value(e, "b") / 255.0, 1);
            pick->set_rgba(rgba);
            green->signal_clicked().connect([this] {
                change("Chroma key colour", [](Project &, Clip &cl) {
                    for (auto &x : cl.effects)
                        if (x.type == "chroma") {
                            x.params["r"] = 0;
                            x.params["g"] = 255;
                            x.params["b"] = 0;
                        }
                });
            });
            blue->signal_clicked().connect([this] {
                change("Chroma key colour", [](Project &, Clip &cl) {
                    for (auto &x : cl.effects)
                        if (x.type == "chroma") {
                            x.params["r"] = 0;
                            x.params["g"] = 0;
                            x.params["b"] = 255;
                        }
                });
            });
            pick->signal_color_set().connect([this, pick] {
                const auto c = pick->get_rgba();
                change("Chroma key colour", [c](Project &, Clip &cl) {
                    for (auto &x : cl.effects)
                        if (x.type == "chroma") {
                            x.params["r"] = std::clamp(c.get_red() * 255.0, 0.0, 255.0);
                            x.params["g"] = std::clamp(c.get_green() * 255.0, 0.0, 255.0);
                            x.params["b"] = std::clamp(c.get_blue() * 255.0, 0.0, 255.0);
                        }
                });
            });
            row->pack_start(*green, Gtk::PACK_SHRINK);
            row->pack_start(*blue, Gtk::PACK_SHRINK);
            row->pack_start(*pick, Gtk::PACK_SHRINK);
            card->body().pack_start(*row, Gtk::PACK_SHRINK);
        }
        if (e.type == "compress") {
            auto *pre = Gtk::manage(new Gtk::ComboBoxText());
            pre->append("0", "Custom");
            pre->append("1", "Voice");
            pre->append("2", "Gentle");
            pre->append("3", "Broadcast");
            pre->set_active_id(std::to_string(int(std::lround(effect_value(e, "preset")))));
            pre->signal_changed().connect([this, pre] {
                if (syncing_)
                    return;
                const int p = std::atoi(pre->get_active_id().c_str());
                change("Compressor preset", [p](Project &, Clip &cl) {
                    for (auto &x : cl.effects)
                        if (x.type == "compress") {
                            x.params["preset"] = p;
                            if (p == 1) {
                                x.params["threshold"] = -18;
                                x.params["ratio"] = 3;
                                x.params["makeup"] = 3;
                            } else if (p == 2) {
                                x.params["threshold"] = -24;
                                x.params["ratio"] = 2;
                                x.params["makeup"] = 2;
                            } else if (p == 3) {
                                x.params["threshold"] = -12;
                                x.params["ratio"] = 4;
                                x.params["makeup"] = 4;
                            }
                            x.params["limit"] = 1;
                        }
                });
            });
            card->body().pack_start(*pre, Gtk::PACK_SHRINK);
        }
        card->set_sensitive(!t->locked);
        fx_list_.pack_start(*card, Gtk::PACK_SHRINK);
        fx_cards_.push_back(fc);
    }
    fx_list_.show_all();
}
