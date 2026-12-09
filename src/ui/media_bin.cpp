// SPDX-License-Identifier: GPL-3.0-or-later
#include "media_bin.hpp"
#include "../engine/effects.hpp"
#include "timeline_view.hpp"
#include "ui_util.hpp"
#include <algorithm>
#include <cmath>
using namespace lve;
MediaBin::MediaBin(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4), editor_(editor) {
    get_style_context()->add_class("lve-media-bin");
    auto *top = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    search_.set_placeholder_text("Search media");
    search_.signal_search_changed().connect([this] { rebuild(); });
    add_.set_label("+");
    add_.set_tooltip_text("Import media");
    add_.signal_clicked().connect([this] { signal_import.emit(); });
    top->pack_start(search_, Gtk::PACK_EXPAND_WIDGET);
    top->pack_start(add_, Gtk::PACK_SHRINK);
    pack_start(*top, Gtk::PACK_SHRINK);
    media_box_.set_selection_mode(Gtk::SELECTION_SINGLE);
    media_box_.set_homogeneous(false);
    media_box_.set_max_children_per_line(2);
    media_box_.set_row_spacing(6);
    media_box_.set_column_spacing(6);
    media_scroll_.add(media_box_);
    media_scroll_.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    titles_box_.set_selection_mode(Gtk::SELECTION_NONE);
    titles_box_.set_homogeneous(true);
    titles_box_.set_max_children_per_line(2);
    titles_scroll_.add(titles_box_);
    transitions_scroll_.add(transitions_box_);
    tabs_.append_page(media_scroll_, "Media");
    tabs_.append_page(titles_scroll_, "Titles");
    tabs_.append_page(transitions_scroll_, "Transitions");
    pack_start(tabs_, Gtk::PACK_EXPAND_WIDGET);
    // Title presets.
    for (const char *name : {"Lower third", "Title card", "Caption", "End slate"}) {
        auto *b = Gtk::manage(new Gtk::Button(name));
        b->set_size_request(100, 56);
        const std::string n = name;
        b->signal_clicked().connect([this, n] { signal_activate.emit("title:" + n); });
        titles_box_.add(*b);
    }
    auto *xf = Gtk::manage(new Gtk::ListBoxRow());
    auto *xl = Gtk::manage(new Gtk::Label("Crossfade  (1.0 s)"));
    xl->set_xalign(0);
    xl->set_margin_start(8);
    xl->set_margin_end(8);
    xl->set_margin_top(6);
    xl->set_margin_bottom(6);
    xf->add(*xl);
    transitions_box_.add(*xf);
    transitions_box_.signal_row_activated().connect([this](Gtk::ListBoxRow *) {
        signal_activate.emit("transition:crossfade");
    });
    changed_ = editor_.signal_changed.connect([this] { rebuild(); });
    media_ = editor_.signal_media.connect([this] { rebuild(); });
    rebuild();
}
void MediaBin::refresh() { rebuild(); }
void MediaBin::rebuild() {
    for (auto *c : media_box_.get_children())
        media_box_.remove(*c);
    const std::string q = search_.get_text().lowercase();
    std::vector<Gtk::TargetEntry> targets = {Gtk::TargetEntry(TimelineView::kMediaTarget, Gtk::TARGET_SAME_APP, 1)};
    for (const auto &m : editor_.project.media) {
        if (!q.empty() && Glib::ustring(m.name).lowercase().find(q) == Glib::ustring::npos)
            continue;
        auto *ev = Gtk::manage(new Gtk::EventBox());
        auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 2));
        box->get_style_context()->add_class("lve-media-tile");
        auto *img = Gtk::manage(new Gtk::DrawingArea());
        img->set_size_request(140, 80);
        const std::string path = m.path;
        const MediaType type = m.type;
        img->signal_draw().connect([this, path, type](const Cairo::RefPtr<Cairo::Context> &cr) {
            const int w = 140, h = 80;
            cr->set_source_rgb(0.18, 0.20, 0.23);
            cr->paint();
            ThumbStrip info;
            if (editor_.analyzer.thumbs(path, info) && !info.png.empty()) {
                try {
                    auto pb = Gdk::Pixbuf::create_from_file(info.png);
                    if (info.count > 1)
                        pb = Gdk::Pixbuf::create_subpixbuf(pb, 0, 0, info.w, info.h);
                    const double s = std::min(double(w) / pb->get_width(), double(h) / pb->get_height());
                    auto scaled = pb->scale_simple(std::max(1, int(pb->get_width() * s)),
                                                   std::max(1, int(pb->get_height() * s)), Gdk::INTERP_BILINEAR);
                    Gdk::Cairo::set_source_pixbuf(cr, scaled, (w - scaled->get_width()) / 2,
                                                  (h - scaled->get_height()) / 2);
                    cr->paint();
                } catch (...) {
                }
            } else if (type == MediaType::Audio) {
                cr->set_source_rgb(0.30, 0.55, 0.35);
                cr->set_line_width(2);
                for (int x = 8; x < w - 8; x += 4) {
                    const double a = 8 + 20 * std::sin(x * 0.18);
                    cr->move_to(x, h / 2 - a / 2);
                    cr->line_to(x, h / 2 + a / 2);
                }
                cr->stroke();
            }
            return true;
        });
        box->pack_start(*img, Gtk::PACK_SHRINK);
        auto *name = Gtk::manage(new Gtk::Label(m.name));
        name->set_ellipsize(Pango::ELLIPSIZE_END);
        name->set_max_width_chars(18);
        name->set_xalign(0);
        box->pack_start(*name, Gtk::PACK_SHRINK);
        std::string meta = m.type == MediaType::Image ? "still" : format_time(m.duration, m.fps > 0 ? m.fps : 30);
        if (m.type == MediaType::Video && m.width)
            meta = std::to_string(m.width) + "\u00d7" + std::to_string(m.height) + "  \u00b7  " + meta;
        auto *sub = Gtk::manage(new Gtk::Label(meta));
        sub->set_xalign(0);
        sub->get_style_context()->add_class("dim-label");
        box->pack_start(*sub, Gtk::PACK_SHRINK);
        ev->add(*box);
        ev->drag_source_set(targets, Gdk::BUTTON1_MASK, Gdk::ACTION_COPY);
        ev->signal_drag_data_get().connect([path](const Glib::RefPtr<Gdk::DragContext> &, Gtk::SelectionData &d, guint, guint) {
            d.set(d.get_target(), 8, reinterpret_cast<const guchar *>(path.data()), int(path.size()));
        });
        ev->signal_button_press_event().connect([this, path](GdkEventButton *e) {
            if (e->type == GDK_2BUTTON_PRESS) {
                signal_activate.emit(path);
                return true;
            }
            return false;
        });
        media_box_.add(*ev);
    }
    media_box_.show_all();
    titles_box_.show_all();
    transitions_box_.show_all();
}
