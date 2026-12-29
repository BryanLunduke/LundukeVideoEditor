// SPDX-License-Identifier: GPL-3.0-or-later
#include "media_bin.hpp"

#include "glyphs.hpp"
#include "render_util.hpp"
#include "theme.hpp"
#include "timeline_view.hpp"
#include "ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <set>

using namespace lve;

namespace {

constexpr int kTileW = 108, kTileH = 61;

std::string short_time(Micros d) {
    const long s = long(std::lround(double(d) / kSecond));
    char buf[32];
    if (s >= 3600)
        std::snprintf(buf, sizeof buf, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else
        std::snprintf(buf, sizeof buf, "%ld:%02ld", s / 60, s % 60);
    return buf;
}

// Draw a small A to B picture of a transition at progress t.
void draw_transition(const Cairo::RefPtr<Cairo::Context> &cr, TransitionType type, double w, double h, double t) {
    const theme::Rgb a{0.25, 0.42, 0.68}, b{0.85, 0.55, 0.20};
    auto fill = [&](theme::Rgb c, double x, double y, double ww, double hh, double alpha = 1) {
        cr->set_source_rgba(c.r, c.g, c.b, alpha);
        cr->rectangle(x, y, ww, hh);
        cr->fill();
    };
    auto label = [&](const char *s, double x, double y) {
        cr->set_source_rgba(1, 1, 1, 0.9);
        cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_BOLD);
        cr->set_font_size(12);
        cr->move_to(x, y);
        cr->show_text(s);
    };
    switch (type) {
    case TransitionType::Crossfade:
        fill(a, 0, 0, w, h);
        fill(b, 0, 0, w, h, t);
        break;
    case TransitionType::DipBlack:
    case TransitionType::DipWhite: {
        const theme::Rgb mid = type == TransitionType::DipBlack ? theme::Rgb{0, 0, 0} : theme::Rgb{1, 1, 1};
        fill(t < 0.5 ? a : b, 0, 0, w, h);
        fill(mid, 0, 0, w, h, 1 - std::fabs(t - 0.5) * 2);
        break;
    }
    case TransitionType::Wipe: {
        fill(a, 0, 0, w, h);
        const double x = w * t;
        fill(b, 0, 0, x, h);
        auto g = Cairo::LinearGradient::create(x, 0, x + 10, 0);
        g->add_color_stop_rgba(0, b.r, b.g, b.b, 1);
        g->add_color_stop_rgba(1, b.r, b.g, b.b, 0);
        cr->set_source(g);
        cr->rectangle(x, 0, 10, h);
        cr->fill();
        break;
    }
    case TransitionType::Slide:
        fill(a, 0, 0, w, h);
        fill(b, w * (1 - t), 0, w, h);
        break;
    }
    if (t <= 0.0)
        label("A", 6, h - 7);
    else if (t >= 1.0)
        label("B", w - 15, h - 7);
}

}  // namespace

MediaBin::MediaBin(Editor &editor) : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6), editor_(editor) {
    get_style_context()->add_class("lve-media-bin");
    set_margin_start(6);
    set_margin_end(6);
    set_margin_top(6);

    tabs_.add_item("media", "Media", "Your imported clips, music and pictures");
    tabs_.add_item("titles", "Titles", "Ready-made titles: drag one onto the timeline");
    tabs_.add_item("transitions", "Transitions", "Drag onto a cut between two clips");
    tabs_.set_active("media");
    tabs_.set_hexpand(true);
    tabs_.set_homogeneous(true);
    for (auto *ch : tabs_.get_children()) {
        ch->set_hexpand(true);
        ch->set_halign(Gtk::ALIGN_FILL);
    }
    pack_start(tabs_, Gtk::PACK_EXPAND_WIDGET);

    // Media page.
    auto *top = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    search_.set_placeholder_text("Search media");
    search_.signal_search_changed().connect([this] {
        signature_.clear();
        rebuild();
    });
    auto *add = glyph::button("plus", "Import media (Ctrl+I)");
    add->signal_clicked().connect([this] { signal_import.emit(); });
    top->pack_start(search_, Gtk::PACK_EXPAND_WIDGET);
    top->pack_start(*add, Gtk::PACK_SHRINK);
    media_page_.pack_start(*top, Gtk::PACK_SHRINK);

    up_btn_ = glyph::button("chev", "Up one folder", "Up");
    folder_btn_ = glyph::button("folder", "New folder", "Folder");
    fav_btn_ = glyph::toggle("sparkle", "Show favourites only", "Star");
    list_btn_ = glyph::toggle("film", "List view", "List");
    folder_btn_->signal_clicked().connect([this] { prompt_new_folder(); });
    up_btn_->signal_clicked().connect([this] {
        if (const auto *f = editor_.project.folder(folder_))
            folder_ = f->parent;
        else
            folder_ = 0;
        signature_.clear();
        rebuild();
    });
    fav_btn_->signal_toggled().connect([this] {
        favorites_only_ = fav_btn_->get_active();
        signature_.clear();
        rebuild();
    });
    list_btn_->signal_toggled().connect([this] {
        list_ = list_btn_->get_active();
        signature_.clear();
        rebuild();
    });
    sort_box_.append("name", "Name");
    sort_box_.append("duration", "Duration");
    sort_box_.append("type", "Type");
    sort_box_.append("added", "Date added");
    sort_box_.append("favorite", "Favourites");
    sort_box_.set_active_id("name");
    sort_box_.signal_changed().connect([this] {
        sort_ = sort_box_.get_active_id();
        signature_.clear();
        rebuild();
    });
    filter_box_.append("0", "All colours");
    filter_box_.append("1", "Red");
    filter_box_.append("2", "Orange");
    filter_box_.append("3", "Yellow");
    filter_box_.append("4", "Green");
    filter_box_.append("5", "Blue");
    filter_box_.append("6", "Purple");
    filter_box_.append("7", "Grey");
    filter_box_.set_active_id("0");
    filter_box_.signal_changed().connect([this] {
        label_filter_ = std::atoi(filter_box_.get_active_id().c_str());
        signature_.clear();
        rebuild();
    });
    crumb_.set_xalign(0);
    crumb_.set_ellipsize(Pango::ELLIPSIZE_END);
    tools_.pack_start(*up_btn_, Gtk::PACK_SHRINK);
    tools_.pack_start(*folder_btn_, Gtk::PACK_SHRINK);
    tools_.pack_start(*fav_btn_, Gtk::PACK_SHRINK);
    tools_.pack_start(*list_btn_, Gtk::PACK_SHRINK);
    media_page_.pack_start(tools_, Gtk::PACK_SHRINK);
    filters_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    filters_->pack_start(sort_box_, Gtk::PACK_EXPAND_WIDGET);
    filters_->pack_start(filter_box_, Gtk::PACK_EXPAND_WIDGET);
    media_page_.pack_start(*filters_, Gtk::PACK_SHRINK);
    media_page_.pack_start(crumb_, Gtk::PACK_SHRINK);
    folders_.set_halign(Gtk::ALIGN_START);
    media_page_.pack_start(folders_, Gtk::PACK_SHRINK);

    for (auto *fb : {&media_box_, &titles_box_, &transitions_box_}) {
        fb->set_selection_mode(Gtk::SELECTION_NONE);
        fb->set_homogeneous(true);
        fb->set_min_children_per_line(2);
        fb->set_max_children_per_line(2);
        fb->set_row_spacing(10);
        fb->set_column_spacing(8);
        fb->set_valign(Gtk::ALIGN_START);
    }
    media_scroll_.add(media_box_);
    // Window show_all() must not reveal the grid while the bin is empty, or
    // the empty card is pushed below the visible pane. Live import shows the
    // scroll explicitly and then allocates it.
    media_scroll_.set_no_show_all(true);
    media_list_.set_selection_mode(Gtk::SELECTION_NONE);
    titles_scroll_.add(titles_box_);
    transitions_scroll_.add(transitions_box_);
    for (auto *sc : {&media_scroll_, &titles_scroll_, &transitions_scroll_}) {
        sc->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        sc->set_min_content_height(80);
        sc->set_propagate_natural_height(false);
        sc->set_size_request(-1, 80);
        sc->set_vexpand(true);
        sc->set_hexpand(true);
    }
    media_page_.set_vexpand(true);
    media_page_.set_size_request(-1, 60);
    media_scroll_.set_vexpand(true);
    media_page_.pack_start(media_scroll_, Gtk::PACK_EXPAND_WIDGET);

    // Empty state.
    empty_.set_valign(Gtk::ALIGN_CENTER);
    empty_.set_vexpand(true);
    empty_.get_style_context()->add_class("empty-state");
    auto *icon = Gtk::manage(new glyph::Icon("import", 36));
    icon->set_color(theme::kAccentHi.r, theme::kAccentHi.g, theme::kAccentHi.b);
    empty_icon_ = icon;
    empty_.pack_start(*icon, Gtk::PACK_SHRINK);
    auto *h = Gtk::manage(new Gtk::Label("No media yet"));
    h->get_style_context()->add_class("h2");
    empty_.pack_start(*h, Gtk::PACK_SHRINK);
    auto *d = dim_text("Import clips, music and pictures, or drop files here from the file manager.", true);
    empty_hint_ = d;
    d->set_justify(Gtk::JUSTIFY_CENTER);
    d->set_max_width_chars(24);
    empty_.pack_start(*d, Gtk::PACK_SHRINK);
    auto *ib = glyph::button("import", "Import media (Ctrl+I)", "Import media\u2026", "accent");
    ib->set_halign(Gtk::ALIGN_CENTER);
    ib->signal_clicked().connect([this] { signal_import.emit(); });
    empty_.pack_start(*ib, Gtk::PACK_SHRINK);
    empty_.show_all();
    empty_.set_no_show_all(true);
    media_scroll_.show_all();
    media_page_.pack_start(empty_, Gtk::PACK_EXPAND_WIDGET);
    tabs_.set_homogeneous(true);

    stack_.add(media_page_, "media");
    stack_.add(titles_scroll_, "titles");
    stack_.add(transitions_scroll_, "transitions");
    // Hidden pages keep the visible page's size so their scrollers are not
    // mistaken for the timeline scroller, and a newly shown page is already
    // allocated instead of staying 1x1.
    stack_.set_homogeneous(true);
    stack_.set_vexpand(true);
    stack_.set_transition_type(theme::animations() ? Gtk::STACK_TRANSITION_TYPE_CROSSFADE
                                                   : Gtk::STACK_TRANSITION_TYPE_NONE);
    stack_.set_transition_duration(120);
    tabs_.signal_changed.connect([this](const std::string &id) {
        stack_.set_visible_child(id);
        reveal_stack_page();
    });
    pack_start(stack_, Gtk::PACK_EXPAND_WIDGET);

    build_titles();
    build_transitions();
    changed_ = editor_.signal_changed.connect([this] { rebuild(); });
    media_ = editor_.signal_media.connect([this] {});
    media_update_ = editor_.signal_media_update.connect([this](const MediaUpdate &u) {
        for (const auto &path : u.paths) {
            if (u.has(AnalyzeThumbnails))
                strips_.erase(path);
            auto it = tiles_.find(path);
            if (it != tiles_.end() && it->second)
                it->second->queue_draw();
        }
        media_box_.queue_draw();
        media_list_.queue_draw();
    });
    rebuild();
}

MediaBin::~MediaBin() {
    if (alive_)
        *alive_ = false;
    for (auto &kv : tiles_)
        if (kv.second)
            kv.second->unreference();
    tiles_.clear();
}

static std::string tile_stamp_of(const MediaItem &m) {
    return std::to_string(m.duration) + "|" + (m.pending ? "1" : "0") + "|" + m.name + "|" + std::to_string(m.label) +
           (m.favorite ? "*" : "") + "|" + std::to_string(m.width) + "x" + std::to_string(m.height);
}

void MediaBin::remember_tile(const std::string &path, Gtk::Widget *w) {
    if (!w)
        return;
    w->reference();
    tiles_[path] = w;
}

void MediaBin::drop_tile(const std::string &path) {
    auto it = tiles_.find(path);
    if (it == tiles_.end())
        return;
    if (it->second)
        it->second->unreference();
    tiles_.erase(it);
    tile_stamp_.erase(path);
}

Gtk::Widget *MediaBin::tile_widget(const std::string &path) const {
    auto it = tiles_.find(path);
    return it == tiles_.end() ? nullptr : it->second;
}

void MediaBin::get_preferred_height_vfunc(int &minimum_height, int &natural_height) const {
    Gtk::Box::get_preferred_height_vfunc(minimum_height, natural_height);
    // The outer bin scroller can shrink the pane. Keep the reported minimum
    // small, and leave the natural height honest so a live-import tile is
    // not laid out below a pane that thinks the bin already fits.
    minimum_height = std::min(minimum_height, 72);
}

void MediaBin::get_preferred_height_for_width_vfunc(int width, int &minimum_height, int &natural_height) const {
    Gtk::Box::get_preferred_height_for_width_vfunc(width, minimum_height, natural_height);
    minimum_height = std::min(minimum_height, 72);
}

void MediaBin::refresh() {
    signature_.clear();
    rebuild();
}

void MediaBin::apply_tile_density() {
    const int tw = compact_ ? 92 : kTileW;
    const int th = compact_ ? 52 : kTileH;
    auto walk = [&](Gtk::FlowBox &fb) {
        for (auto *child : fb.get_children()) {
            Gtk::Widget *inner = child;
            if (auto *fbchild = dynamic_cast<Gtk::FlowBoxChild *>(child))
                inner = fbchild->get_child();
            auto *ev = dynamic_cast<Gtk::EventBox *>(inner);
            if (!ev)
                continue;
            auto *box = dynamic_cast<Gtk::Box *>(ev->get_child());
            if (!box)
                continue;
            for (auto *ch : box->get_children()) {
                if (auto *img = dynamic_cast<Gtk::DrawingArea *>(ch)) {
                    int cw = 0, chh = 0;
                    img->get_size_request(cw, chh);
                    if (cw != tw || chh != th)
                        img->set_size_request(tw, th);
                }
                if (auto *lab = dynamic_cast<Gtk::Label *>(ch)) {
                    if (lab->get_style_context()->has_class("tile-meta") ||
                        lab->get_style_context()->has_class("tile-name")) {
                        if (lab->get_visible() == compact_)
                            lab->set_visible(!compact_);
                    }
                }
            }
        }
    };
    walk(media_box_);
    walk(titles_box_);
    walk(transitions_box_);
    titles_box_.queue_resize();
    transitions_box_.queue_resize();
    titles_scroll_.queue_resize();
    transitions_scroll_.queue_resize();
}

void MediaBin::fit_stack_in_bin() {
    if (!get_realized() || get_allocated_height() < 16)
        return;
    int sx = 0, sy = 0;
    if (!stack_.translate_coordinates(*this, 0, 0, sx, sy))
        return;
    const int avail = get_allocated_height() - sy;
    if (avail < 24)
        return;
    Gtk::Allocation sa = stack_.get_allocation();
    if (sa.get_height() <= avail)
        return;
    sa.set_height(avail);
    stack_.size_allocate(sa);
}

void MediaBin::on_size_allocate(Gtk::Allocation &allocation) {
    Gtk::Box::on_size_allocate(allocation);
    fit_stack_in_bin();
}

void MediaBin::reveal_stack_page() {
    // GtkStack leaves a page that was hidden at realize at 1x1. Switching
    // tabs does not change the bin's size, so ask GTK to allocate the newly
    // shown page through the normal hierarchy. Manual size_allocate left
    // tiles painted but 1x1 for input.
    if (Gtk::Widget *page = stack_.get_visible_child()) {
        page->show();
        // show_all() on the media page would reveal the folder tools and
        // filters that compact layout hid, and it can cover the empty card.
        if (page == &media_page_) {
            const bool empty = editor_.project.media.empty() && editor_.project.folders.empty();
            show_media_view(empty);
            set_compact(compact_);
        } else {
            page->show_all();
        }
        page->queue_resize();
    }
    stack_.queue_resize();
    queue_resize();
    if (get_realized()) {
        stack_.check_resize();
        check_resize();
    }
}

void MediaBin::set_compact(bool on) {
    const bool changed = compact_ != on;
    compact_ = on;
    const int n = on ? 1 : 2;
    for (auto *fb : {&media_box_, &titles_box_, &transitions_box_})
        fb->set_min_children_per_line(n);
    search_.set_width_chars(on ? 6 : 12);
    if (folder_btn_)
        folder_btn_->set_tooltip_text("New folder");
    if (empty_hint_)
        empty_hint_->set_max_width_chars(on ? 12 : 24);
    for (auto *ch : tabs_.get_children()) {
        if (auto *b = dynamic_cast<Gtk::ToggleButton *>(ch)) {
            const std::string t = b->get_label();
            if (t == "Transitions" || t == "Trans." || t == "Cuts") {
                // set_compact runs on every window allocate. Replacing the
                // label each time left the new GtkLabel at 1x1, so the
                // Transitions tab stayed blank even when the bin was wide.
                // Keep the full name. The default bin is wide enough for
                // Media, Titles and Transitions once the label is allowed
                // to allocate.
                const char *want = "Transitions";
                if (t != want)
                    b->set_label(want);
                if (Gtk::Widget *lab = b->get_child()) {
                    lab->set_visible(true);
                    lab->show();
                }
            }
        }
    }
    set_size_request(on ? 200 : 220, -1);
    auto hide_lab = [on](Gtk::Widget *w) {
        auto *btn = dynamic_cast<Gtk::Button *>(w);
        if (!btn)
            return;
        if (auto *box = dynamic_cast<Gtk::Box *>(btn->get_child()))
            for (auto *ch : box->get_children())
                if (auto *lab = dynamic_cast<Gtk::Label *>(ch))
                    lab->set_visible(!on);
    };
    hide_lab(up_btn_);
    hide_lab(folder_btn_);
    hide_lab(fav_btn_);
    hide_lab(list_btn_);
    empty_.set_spacing(on ? 2 : 8);
    // A short bin cannot centre the empty card; keep "No media yet" under the tools.
    empty_.set_valign(on ? Gtk::ALIGN_START : Gtk::ALIGN_CENTER);
    if (empty_icon_)
        empty_icon_->set_visible(!on);
    media_page_.set_spacing(on ? 2 : 6);
    for (auto *sc : {&media_scroll_, &titles_scroll_, &transitions_scroll_}) {
        sc->set_min_content_height(on ? 52 : 80);
        sc->set_size_request(-1, on ? 52 : 80);
    }
    sort_box_.set_visible(!on);
    filter_box_.set_visible(!on);
    if (filters_)
        filters_->set_visible(!on);
    crumb_.set_visible(!on);
    // A short bin cannot also hold the folder tools and still show a tile.
    tools_.set_visible(!on);
    if (empty_hint_)
        empty_hint_->set_visible(!on);
    stack_.set_size_request(-1, on ? 64 : -1);
    set_size_request(on ? 200 : 220, on ? 96 : -1);
    if (changed)
        apply_tile_density();
}

void MediaBin::make_draggable(Gtk::Widget &w, const std::string &payload) {
    std::vector<Gtk::TargetEntry> targets = {Gtk::TargetEntry(TimelineView::kMediaTarget, Gtk::TARGET_SAME_APP, 1)};
    w.drag_source_set(targets, Gdk::BUTTON1_MASK, Gdk::ACTION_COPY);
    w.signal_drag_data_get().connect(
        [payload](const Glib::RefPtr<Gdk::DragContext> &, Gtk::SelectionData &d, guint, guint) {
            d.set(d.get_target(), 8, reinterpret_cast<const guchar *>(payload.data()), int(payload.size()));
        });
}

Glib::RefPtr<Gdk::Pixbuf> MediaBin::strip_for(const std::string &path, ThumbStrip &info) {
    if (auto *hit = strips_.get(path); hit && hit->first) {
        info = hit->second;
        return hit->first;
    }
    ThumbStrip ts;
    if (!editor_.analyzer.thumbs(path, ts) || ts.png.empty() || ts.count < 1)
        return {};
    try {
        auto pb = Gdk::Pixbuf::create_from_file(ts.png);
        const std::size_t bytes = pb ? std::size_t(pb->get_rowstride()) * std::size_t(std::max(0, pb->get_height())) : 1;
        strips_.put(path, {pb, ts}, bytes);
        info = ts;
        return pb;
    } catch (...) {
        return {};
    }
}

Gtk::Widget *MediaBin::make_tile(const MediaItem &m) {
    auto *ev = Gtk::manage(new Gtk::EventBox());
    // Review-1 V5: an offline file says how to fix it here, not on the tile.
    const std::string tip = m.pending ? m.name + "\nReading this file…"
                                      : m.name + (m.codecs.empty() ? "" : "\n" + m.codecs) + "\nDouble-click to add at the playhead";
    ev->set_has_tooltip(true);
    ev->signal_query_tooltip().connect(
        [tip, path = m.path](int, int, bool, const Glib::RefPtr<Gtk::Tooltip> &t) {
            if (Glib::file_test(path, Glib::FILE_TEST_EXISTS))
                t->set_text(tip);
            else
                t->set_text("Offline: this file isn't on this computer.\nRight-click the tile and pick Locate File to find it.");
            return true;
        });
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 3));
    auto *img = Gtk::manage(new Gtk::DrawingArea());
    img->set_size_request(kTileW, kTileH);
    img->add_events(Gdk::POINTER_MOTION_MASK | Gdk::LEAVE_NOTIFY_MASK);
    auto hover = std::make_shared<double>(-1);
    const std::string path = m.path;
    const MediaType type = m.type;
    const Micros dur = m.duration;
    img->signal_draw().connect([this, img, hover, path, type, dur](const Cairo::RefPtr<Cairo::Context> &cr) {
        const double w = img->get_allocated_width(), h = img->get_allocated_height();
        theme::rounded_rect(cr, 0.5, 0.5, w - 1, h - 1, 7);
        cr->save();
        cr->clip_preserve();
        cr->set_source_rgb(0.12, 0.135, 0.155);
        cr->fill();
        ThumbStrip info;
        auto pb = type == MediaType::Audio ? Glib::RefPtr<Gdk::Pixbuf>() : strip_for(path, info);
        if (pb && info.w > 0 && info.h > 0) {
            int idx = 0;
            if (*hover >= 0 && info.count > 1)
                idx = std::clamp(int(*hover * info.count), 0, info.count - 1);
            else if (info.count > 2)
                idx = info.count / 3;
            const double s = std::max(w / info.w, h / info.h);
            cr->translate((w - info.w * s) / 2, (h - info.h * s) / 2);
            cr->scale(s, s);
            Gdk::Cairo::set_source_pixbuf(cr, pb, -idx * info.w, 0);
            cr->rectangle(0, 0, info.w, info.h);
            cr->fill();
            cr->restore();
            cr->save();
        } else if (type == MediaType::Audio) {
            const auto c = theme::kMusic;
            const theme::Rgb tint = theme::mix(c, {1, 1, 1}, 0.4);
            cr->set_source_rgba(c.r, c.g, c.b, 0.35);
            cr->paint();
            cr->set_source_rgb(tint.r, tint.g, tint.b);
            for (double x = 10; x < w - 10; x += 3) {
                const double a = 5 + (h / 2 - 12) * std::fabs(std::sin(x * 0.21) * std::cos(x * 0.053));
                theme::rounded_rect(cr, x, h / 2 - a, 2, a * 2, 1);
                cr->fill();
            }
        }
        cr->restore();
        // Scrub position.
        if (*hover >= 0 && type == MediaType::Video) {
            cr->set_source_rgb(theme::kPlayhead.r, theme::kPlayhead.g, theme::kPlayhead.b);
            cr->rectangle(std::floor(*hover * w), 0, 1.5, h);
            cr->fill();
        }
        // Type badge and length.
        const char *g = type == MediaType::Audio ? "music" : type == MediaType::Image ? "image" : "film";
        theme::rounded_rect(cr, 5, 5, 18, 16, 4);
        cr->set_source_rgba(0, 0, 0, 0.6);
        cr->fill();
        cr->save();
        cr->translate(7, 6);
        cr->set_source_rgb(1, 1, 1);
        glyph::draw(cr, g, 14);
        cr->restore();
        if (type != MediaType::Image) {
            const std::string d = short_time(dur);
            cr->select_font_face("Monospace", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_BOLD);
            cr->set_font_size(9);
            Cairo::TextExtents te;
            cr->get_text_extents(d, te);
            const double bw = te.x_advance + 10;
            theme::rounded_rect(cr, w - bw - 5, h - 20, bw, 15, 4);
            cr->set_source_rgba(0, 0, 0, 0.65);
            cr->fill();
            cr->set_source_rgb(1, 1, 1);
            cr->move_to(w - bw, h - 9);
            cr->show_text(d);
        }
        const MediaItem *live = editor_.project.media_item(path);
        if (live && live->pending) {
            cr->set_source_rgba(0.08, 0.10, 0.14, 0.55);
            theme::rounded_rect(cr, 0, 0, w, h, 7);
            cr->fill();
            cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_BOLD);
            cr->set_font_size(10);
            Cairo::TextExtents te;
            const std::string rd = "Reading…";
            cr->get_text_extents(rd, te);
            cr->set_source_rgb(1, 1, 1);
            cr->move_to(std::max(4.0, (w - te.x_advance) / 2), h / 2 + 4);
            cr->show_text(rd);
        }
        // A file that is not on this computer: red wash and a label.
        if (!Glib::file_test(path, Glib::FILE_TEST_EXISTS)) {
            cr->set_source_rgba(0.55, 0.08, 0.08, 0.6);
            theme::rounded_rect(cr, 0, 0, w, h, 7);
            cr->fill();
            cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_BOLD);
            cr->set_font_size(10);
            Cairo::TextExtents te;
            const std::string off = "Offline";
            cr->get_text_extents(off, te);
            cr->set_source_rgb(1, 1, 1);
            cr->move_to(std::max(4.0, (w - te.x_advance) / 2), h / 2 + 4);
            cr->show_text(off);
        }
        // Used on the timeline: a small neon dot.
        bool used = false;
        for (const auto &t : editor_.project.tracks)
            for (const auto &c : t.clips)
                if (c.path == path)
                    used = true;
        if (used) {
            cr->arc(w - 10, 11, 3.5, 0, 2 * M_PI);
            cr->set_source_rgb(theme::kAccentHi.r, theme::kAccentHi.g, theme::kAccentHi.b);
            cr->fill();
        }
        if (live && live->favorite) {
            cr->set_source_rgb(1.0, 0.84, 0.2);
            cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_BOLD);
            cr->set_font_size(12);
            cr->move_to(w - 24, 14);
            cr->show_text("★");
        }
        if (live && live->label) {
            static const double cols[][3] = {{0, 0, 0},       {0.86, 0.22, 0.22}, {0.92, 0.52, 0.16}, {0.90, 0.78, 0.18},
                                            {0.28, 0.70, 0.32}, {0.24, 0.48, 0.86}, {0.62, 0.34, 0.78}, {0.55, 0.55, 0.58}};
            const int li = std::clamp(live->label, 0, 7);
            cr->arc(12, h - 12, 4.5, 0, 2 * M_PI);
            cr->set_source_rgb(cols[li][0], cols[li][1], cols[li][2]);
            cr->fill();
        }
        // Selection ring.
        if (selected_ == path) {
            theme::rounded_rect(cr, 1, 1, w - 2, h - 2, 7);
            cr->set_source_rgb(theme::kAccentHi.r, theme::kAccentHi.g, theme::kAccentHi.b);
            cr->set_line_width(2);
            cr->stroke();
        } else {
            theme::rounded_rect(cr, 0.5, 0.5, w - 1, h - 1, 7);
            cr->set_source_rgba(1, 1, 1, *hover >= 0 ? 0.35 : 0.08);
            cr->set_line_width(1);
            cr->stroke();
        }
        return true;
    });
    img->signal_motion_notify_event().connect([img, hover](GdkEventMotion *e) {
        *hover = std::clamp(e->x / std::max(1, img->get_allocated_width()), 0.0, 0.999);
        img->queue_draw();
        return false;
    });
    img->signal_leave_notify_event().connect([img, hover](GdkEventCrossing *) {
        *hover = -1;
        img->queue_draw();
        return false;
    });
    box->pack_start(*img, Gtk::PACK_SHRINK);
    auto *name = Gtk::manage(new Gtk::Label(m.name));
    name->set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    name->set_max_width_chars(14);
    name->set_xalign(0);
    name->get_style_context()->add_class("tile-name");
    box->pack_start(*name, Gtk::PACK_SHRINK);
    std::string meta = m.type == MediaType::Image ? "Picture" : m.type == MediaType::Audio ? "Audio" : "Video";
    if (m.type != MediaType::Audio && m.width)
        meta += "  \u00b7  " + std::to_string(m.width) + "\u00d7" + std::to_string(m.height);
    auto *sub = Gtk::manage(new Gtk::Label(meta));
    sub->set_xalign(0);
    sub->get_style_context()->add_class("dim-label");
    sub->get_style_context()->add_class("tile-meta");
    box->pack_start(*sub, Gtk::PACK_SHRINK);
    ev->add(*box);
    make_draggable(*ev, path);
    ev->signal_button_press_event().connect([this, path](GdkEventButton *e) {
        if (e->button == 3 && e->type == GDK_BUTTON_PRESS) {
            selected_ = path;
            media_box_.queue_draw();
            tile_menu(path, e);
            return true;
        }
        if (e->button != 1)
            return false;
        if (e->type == GDK_2BUTTON_PRESS) {
            signal_activate.emit(path);
            return true;
        }
        selected_ = path;
        media_box_.queue_draw();
        return false;
    });
    return ev;
}

void MediaBin::tile_menu(const std::string &path, GdkEventButton *e) {
    for (auto *w : menu_.get_children())
        menu_.remove(*w);
    const bool missing = !Glib::file_test(path, Glib::FILE_TEST_EXISTS);
    const bool used = editor_.project.media_used(path);
    auto *add = Gtk::manage(new Gtk::MenuItem("_Add at Playhead", true));
    add->signal_activate().connect([this, path] { signal_activate.emit(path); });
    add->set_sensitive(!missing);
    menu_.append(*add);
    auto *src = Gtk::manage(new Gtk::MenuItem("Open in _Source Monitor", true));
    src->signal_activate().connect([this, path] { signal_source.emit(path); });
    src->set_sensitive(!missing);
    menu_.append(*src);
    if (missing) {
        auto *loc = Gtk::manage(new Gtk::MenuItem("_Locate File\u2026", true));
        loc->signal_activate().connect([this, path] { signal_locate.emit(path); });
        menu_.append(*loc);
    }
    menu_.append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
    const MediaItem *item = editor_.project.media_item(path);
    auto *fav = Gtk::manage(new Gtk::MenuItem(item && item->favorite ? "Remove from _Favourites" : "Add to _Favourites", true));
    fav->signal_activate().connect([this, path] {
        editor_.edit("Favourite", [path](Project &p) {
            const MediaItem *m = p.media_item(path);
            return m && p.set_media_favorite(path, !m->favorite);
        });
    });
    menu_.append(*fav);
    auto *labels = Gtk::manage(new Gtk::MenuItem("_Colour label", true));
    auto *lm = Gtk::manage(new Gtk::Menu());
    const char *names[] = {"None", "Red", "Orange", "Yellow", "Green", "Blue", "Purple", "Grey"};
    for (int i = 0; i < 8; ++i) {
        auto *mi = Gtk::manage(new Gtk::MenuItem(names[i]));
        mi->signal_activate().connect([this, path, i] {
            editor_.edit("Colour label", [path, i](Project &p) { return p.set_media_label(path, i); });
        });
        lm->append(*mi);
    }
    labels->set_submenu(*lm);
    menu_.append(*labels);
    auto *move = Gtk::manage(new Gtk::MenuItem("_Move to folder", true));
    auto *mm = Gtk::manage(new Gtk::Menu());
    auto *root = Gtk::manage(new Gtk::MenuItem("Media bin"));
    root->signal_activate().connect([this, path] {
        editor_.edit("Move to folder", [path](Project &p) { return p.move_media_to_folder(path, 0); });
    });
    mm->append(*root);
    for (const auto &f : editor_.project.folders) {
        auto *mi = Gtk::manage(new Gtk::MenuItem(f.name));
        const int id = f.id;
        mi->signal_activate().connect([this, path, id] {
            editor_.edit("Move to folder", [path, id](Project &p) { return p.move_media_to_folder(path, id); });
        });
        mm->append(*mi);
    }
    move->set_submenu(*mm);
    menu_.append(*move);
    menu_.append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
    auto *rm = Gtk::manage(new Gtk::MenuItem(used ? "Remove from Project (used on the timeline)" : "_Remove from Project", true));
    rm->set_sensitive(!used);
    if (used)
        rm->set_tooltip_text("Delete the clips that use it first");
    rm->signal_activate().connect([this, path] { signal_remove.emit(path); });
    menu_.append(*rm);
    menu_.show_all();
    if (!menu_.get_attach_widget())
        menu_.attach_to_widget(*this);
    menu_.popup_at_pointer(reinterpret_cast<GdkEvent *>(e));
}

bool MediaBin::visible_item(const MediaItem &m, const Glib::ustring &q) const {
    if (m.folder != folder_ && q.empty())
        return false;
    if (!q.empty() && Glib::ustring(m.name).lowercase().find(q) == Glib::ustring::npos)
        return false;
    if (favorites_only_ && !m.favorite)
        return false;
    if (label_filter_ && m.label != label_filter_)
        return false;
    return true;
}

std::vector<MediaItem> MediaBin::shown_items() const {
    const Glib::ustring q = search_.get_text().lowercase();
    std::vector<MediaItem> out;
    for (const auto &m : editor_.project.media)
        if (visible_item(m, q))
            out.push_back(m);
    std::sort(out.begin(), out.end(), [this](const MediaItem &a, const MediaItem &b) {
        if (sort_ == "duration")
            return a.duration < b.duration;
        if (sort_ == "type")
            return a.type < b.type || (a.type == b.type && a.name < b.name);
        if (sort_ == "added")
            return a.added < b.added;
        if (sort_ == "favorite")
            return a.favorite != b.favorite ? a.favorite > b.favorite : a.name < b.name;
        return a.name < b.name;
    });
    return out;
}

void MediaBin::rebuild_folders() {
    for (auto *c : folders_.get_children())
        folders_.remove(*c);
    for (const auto &f : editor_.project.folders) {
        if (f.parent != folder_)
            continue;
        folders_.pack_start(*make_folder_tile(f), Gtk::PACK_SHRINK);
    }
    folders_.set_visible(!folders_.get_children().empty());
    folders_.show_all();
    std::string crumb = "Media";
    int id = folder_;
    std::vector<std::string> parts;
    while (id) {
        const MediaFolder *f = editor_.project.folder(id);
        if (!f)
            break;
        parts.push_back(f->name);
        id = f->parent;
    }
    for (auto it = parts.rbegin(); it != parts.rend(); ++it)
        crumb += " / " + *it;
    crumb_.set_text(crumb);
    if (up_btn_)
        up_btn_->set_sensitive(folder_ != 0);
}

void MediaBin::rebuild() {
    // Rebuild the tiles only when the media list changes; otherwise just
    // redraw (the "used" dots follow timeline edits).
    const std::string q = search_.get_text().lowercase();
    std::string view = q + "|" + std::to_string(folder_) + "|" + sort_ + "|" + (list_ ? "L" : "G") + "|" +
                       (favorites_only_ ? "F" : "") + std::to_string(label_filter_) + "\n";
    for (const auto &f : editor_.project.folders)
        view += "f" + std::to_string(f.id) + f.name + "\n";
    std::string sig = view;
    for (const auto &m : editor_.project.media)
        sig += m.path + "|" + std::to_string(m.duration) + "|" + (m.pending ? "1" : "0") + "|" +
               std::to_string(m.folder) + "|" + std::to_string(m.label) + (m.favorite ? "*" : "") + "|" + m.name +
               "\n";
    if (sig == signature_) {
        media_box_.queue_draw();
        media_list_.queue_draw();
        return;
    }
    const bool view_changed = view != view_signature_ || tiles_.empty();
    signature_ = sig;
    view_signature_ = view;
    if (view_changed)
        rebuild_full();
    else
        rebuild_incremental();
}

void MediaBin::rebuild_full() {
    ++full_rebuilds_;
    rebuild_folders();
    if (auto *topw = get_toplevel())
        topw->queue_draw();
    for (auto *c : media_box_.get_children())
        media_box_.remove(*c);
    for (auto *c : media_list_.get_children())
        media_list_.remove(*c);
    for (auto &kv : tiles_)
        if (kv.second)
            kv.second->unreference();
    tiles_.clear();
    tile_stamp_.clear();
    for (const auto &m : shown_items()) {
        Gtk::Widget *w = list_ ? make_list_row(m) : make_tile(m);
        if (list_)
            media_list_.append(*w);
        else
            media_box_.add(*w);
        remember_tile(m.path, w);
        tile_stamp_[m.path] = tile_stamp_of(m);
        ++tiles_created_;
    }
    const bool empty = editor_.project.media.empty() && editor_.project.folders.empty();
    show_media_view(empty);
    if (list_) {
        attach_media_child(media_list_);
        media_list_.show_all();
    } else {
        attach_media_child(media_box_);
        media_box_.show_all();
    }
    show_media_view(empty);
    apply_tile_density();
    media_page_.queue_resize();
}

void MediaBin::attach_media_child(Gtk::Widget &child) {
    // Gtk::ScrolledWindow::get_child() is the viewport, not the grid. Comparing
    // it with media_box_ always failed, so every rebuild tore the viewport
    // down and the live-import tile never stayed mapped in the bin.
    Gtk::Widget *cur = media_scroll_.get_child();
    if (auto *vp = dynamic_cast<Gtk::Viewport *>(cur))
        cur = vp->get_child();
    if (cur == &child)
        return;
    if (media_scroll_.get_child())
        media_scroll_.remove();
    media_scroll_.add(child);
}

void MediaBin::show_media_view(bool empty) {
    // Show the chosen child and its descendants, then ask the page to
    // allocate and redraw. A live import used to leave the grid unmapped.
    if (empty) {
        media_scroll_.hide();
        empty_.show();
        empty_.show_all();
        if (empty_icon_)
            empty_icon_->set_visible(!compact_);
        if (empty_hint_)
            empty_hint_->set_visible(!compact_);
        tools_.set_visible(!compact_);
    } else {
        tools_.set_visible(!compact_);
        empty_.hide();
        media_scroll_.set_vexpand(true);
        media_scroll_.show();
        media_scroll_.show_all();
        if (Gtk::Widget *child = media_scroll_.get_child())
            child->show_all();
        for (auto *ch : media_box_.get_children())
            ch->show_all();
    }
    media_scroll_.queue_resize();
    media_page_.queue_resize();
    stack_.queue_resize();
    queue_resize();
    // Showing a no-show-all scroller does not always reallocate the page.
    // check_resize lets GTK give the grid its real size so tiles can be clicked.
    if (media_page_.get_realized())
        media_page_.check_resize();
    if (stack_.get_realized())
        stack_.check_resize();
    if (get_realized())
        check_resize();
    // One idle pass lets a live import allocate the grid. Do not call
    // show_media_view() from that idle: it would schedule itself forever
    // and stall the preview draw.
    if (!media_view_idle_) {
        media_view_idle_ = true;
        auto alive = alive_;
        Glib::signal_idle().connect_once([this, alive] {
            if (!alive || !*alive)
                return;
            media_view_idle_ = false;
            if (editor_.project.media.empty() && editor_.project.folders.empty())
                return;
            media_scroll_.show();
            media_scroll_.show_all();
            media_box_.show_all();
            media_list_.show_all();
            media_box_.queue_resize();
            media_list_.queue_resize();
            media_page_.queue_resize();
            media_scroll_.queue_resize();
            queue_resize();
            if (media_page_.get_realized())
                media_page_.check_resize();
            apply_tile_density();
        });
    }
}

void MediaBin::rebuild_incremental() {
    rebuild_folders();
    const auto shown = shown_items();
    std::set<std::string> want;
    for (const auto &m : shown)
        want.insert(m.path);

    // Drop tiles that left the view; keep the rest alive.
    std::vector<std::string> gone;
    for (const auto &kv : tiles_)
        if (!want.count(kv.first))
            gone.push_back(kv.first);
    for (const auto &path : gone) {
        if (Gtk::Widget *w = tiles_[path]) {
            if (w->get_parent())
                w->get_parent()->remove(*w);
        }
        drop_tile(path);
    }

    for (const auto &m : shown) {
        auto it = tiles_.find(m.path);
        const bool fresh = it == tiles_.end() || !it->second || tile_stamp_[m.path] != tile_stamp_of(m);
        if (!fresh)
            continue;
        if (Gtk::Widget *old = tile_widget(m.path)) {
            if (old->get_parent())
                old->get_parent()->remove(*old);
            drop_tile(m.path);
        }
        Gtk::Widget *w = list_ ? make_list_row(m) : make_tile(m);
        remember_tile(m.path, w);
        tile_stamp_[m.path] = tile_stamp_of(m);
        ++tiles_created_;
    }

    // Re-pack in sort order without destroying unchanged tiles.
    // FlowBox/ListBox wrap each tile; remove the wrapper so an empty
    // FlowBoxChild cannot stay behind after a live import refresh.
    auto unpack = [](Gtk::Container &box) {
        auto kids = box.get_children();
        for (auto *c : kids)
            box.remove(*c);
    };
    unpack(media_box_);
    unpack(media_list_);
    for (const auto &m : shown) {
        Gtk::Widget *w = tile_widget(m.path);
        if (!w)
            continue;
        if (w->get_parent())
            w->get_parent()->remove(*w);
        if (list_)
            media_list_.append(*w);
        else
            media_box_.add(*w);
        w->show_all();
    }
    apply_tile_density();

    const bool empty = editor_.project.media.empty() && editor_.project.folders.empty();
    if (list_) {
        attach_media_child(media_list_);
        media_list_.show_all();
    } else {
        attach_media_child(media_box_);
        media_box_.show_all();
    }
    show_media_view(empty);
    media_page_.queue_resize();
}

void MediaBin::build_titles() {
    for (const auto &name : ui::title_presets()) {
        auto *ev = Gtk::manage(new Gtk::EventBox());
        ev->set_tooltip_text("Drag onto the timeline, or double-click to add at the playhead");
        auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 3));
        auto *img = Gtk::manage(new Gtk::DrawingArea());
        img->set_size_request(kTileW, kTileH);
        // Move the pointer across a tile to play the title's animation in.
        img->add_events(Gdk::POINTER_MOTION_MASK | Gdk::LEAVE_NOTIFY_MASK);
        auto hover = std::make_shared<double>(-1);
        img->signal_motion_notify_event().connect([img, hover](GdkEventMotion *e) {
            *hover = std::clamp(e->x / std::max(1, img->get_allocated_width()), 0.0, 0.999);
            img->queue_draw();
            return false;
        });
        img->signal_leave_notify_event().connect([img, hover](GdkEventCrossing *) {
            *hover = -1;
            img->queue_draw();
            return false;
        });
        img->signal_draw().connect([img, name, hover](const Cairo::RefPtr<Cairo::Context> &cr) {
            const double w = img->get_allocated_width(), h = img->get_allocated_height();
            theme::rounded_rect(cr, 0.5, 0.5, w - 1, h - 1, 7);
            cr->save();
            cr->clip();
            const int step = *hover >= 0 ? int(*hover * 8) : -1;
            if (auto pb = ui::title_preview(name, int(w), int(h), step)) {
                const double s = std::max(w / pb->get_width(), h / pb->get_height());
                cr->translate((w - pb->get_width() * s) / 2, (h - pb->get_height() * s) / 2);
                cr->scale(s, s);
                Gdk::Cairo::set_source_pixbuf(cr, pb, 0, 0);
                cr->paint();
            } else {
                cr->set_source_rgb(0.12, 0.135, 0.155);
                cr->paint();
            }
            cr->restore();
            theme::rounded_rect(cr, 0.5, 0.5, w - 1, h - 1, 7);
            cr->set_source_rgba(1, 1, 1, 0.1);
            cr->set_line_width(1);
            cr->stroke();
            return true;
        });
        box->pack_start(*img, Gtk::PACK_SHRINK);
        auto *l = Gtk::manage(new Gtk::Label(name));
        l->set_xalign(0);
        l->get_style_context()->add_class("tile-name");
        box->pack_start(*l, Gtk::PACK_SHRINK);
        static const std::map<std::string, std::string> kAbout = {{"Lower third", "Name and role, bottom left"},
                                                                 {"Title card", "Big centred title"},
                                                                 {"Caption", "One line, bottom centre"},
                                                                 {"End slate", "Thanks and a link"},
                                                                 {"Rolling Credits", "Scrolls up the picture"}};
        auto ab = kAbout.find(name);
        auto *d = Gtk::manage(new Gtk::Label(ab != kAbout.end() ? ab->second : ""));
        d->set_xalign(0);
        d->set_ellipsize(Pango::ELLIPSIZE_END);
        d->get_style_context()->add_class("dim-label");
        d->get_style_context()->add_class("tile-meta");
        box->pack_start(*d, Gtk::PACK_SHRINK);
        ev->add(*box);
        make_draggable(*ev, "title:" + name);
        ev->signal_button_press_event().connect([this, name](GdkEventButton *e) {
            if (e->button == 1 && e->type == GDK_2BUTTON_PRESS) {
                signal_activate.emit("title:" + name);
                return true;
            }
            return false;
        });
        titles_box_.add(*ev);
    }
    titles_box_.show_all();
    apply_tile_density();
}

void MediaBin::build_transitions() {
    for (int i = 0; i < kTransitionTypes; ++i) {
        const auto type = TransitionType(i);
        auto *ev = Gtk::manage(new Gtk::EventBox());
        ev->set_tooltip_text("Drag onto a cut between two clips, or double-click to use it on the selected clip");
        auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 3));
        auto *img = Gtk::manage(new Gtk::DrawingArea());
        img->set_size_request(kTileW, kTileH);
        img->add_events(Gdk::POINTER_MOTION_MASK | Gdk::LEAVE_NOTIFY_MASK);
        auto hover = std::make_shared<double>(-1);
        img->signal_draw().connect([img, type, hover](const Cairo::RefPtr<Cairo::Context> &cr) {
            const double w = img->get_allocated_width(), h = img->get_allocated_height();
            theme::rounded_rect(cr, 0.5, 0.5, w - 1, h - 1, 7);
            cr->save();
            cr->clip();
            if (*hover >= 0) {
                draw_transition(cr, type, w, h, *hover);
            } else {
                // At rest: A, the middle of the transition, B.
                const double pw = std::floor(w / 3);
                for (int k = 0; k < 3; ++k) {
                    cr->save();
                    const double x0 = k * pw, ww = k == 2 ? w - 2 * pw : pw;
                    cr->rectangle(x0, 0, ww, h);
                    cr->clip();
                    cr->translate(x0, 0);
                    draw_transition(cr, type, ww, h, k == 0 ? 0.0 : k == 1 ? 0.5 : 1.0);
                    cr->restore();
                }
                cr->set_source_rgba(0, 0, 0, 0.55);
                for (int k = 1; k < 3; ++k)
                    cr->rectangle(k * pw - 0.5, 0, 1, h);
                cr->fill();
            }
            cr->restore();
            theme::rounded_rect(cr, 0.5, 0.5, w - 1, h - 1, 7);
            cr->set_source_rgba(1, 1, 1, *hover >= 0 ? 0.35 : 0.1);
            cr->set_line_width(1);
            cr->stroke();
            return true;
        });
        // Hover plays the transition by pointer position.
        img->signal_motion_notify_event().connect([img, hover](GdkEventMotion *e) {
            *hover = std::clamp(e->x / std::max(1, img->get_allocated_width()), 0.0, 1.0);
            img->queue_draw();
            return false;
        });
        img->signal_leave_notify_event().connect([img, hover](GdkEventCrossing *) {
            *hover = -1;
            img->queue_draw();
            return false;
        });
        box->pack_start(*img, Gtk::PACK_SHRINK);
        auto *l = Gtk::manage(new Gtk::Label(transition_name(type)));
        l->set_xalign(0);
        l->get_style_context()->add_class("tile-name");
        box->pack_start(*l, Gtk::PACK_SHRINK);
        ev->add(*box);
        const std::string key = std::string("transition:") + transition_key(type);
        make_draggable(*ev, key);
        ev->signal_button_press_event().connect([this, key](GdkEventButton *e) {
            if (e->button == 1 && e->type == GDK_2BUTTON_PRESS) {
                signal_activate.emit(key);
                return true;
            }
            return false;
        });
        transitions_box_.add(*ev);
    }
    transitions_box_.show_all();
    apply_tile_density();
}

void MediaBin::make_folder_drop(Gtk::Widget &w, int folder) {
    std::vector<Gtk::TargetEntry> targets = {Gtk::TargetEntry(TimelineView::kMediaTarget, Gtk::TARGET_SAME_APP, 1)};
    w.drag_dest_set(targets, Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    w.signal_drag_data_received().connect(
        [this, folder](const Glib::RefPtr<Gdk::DragContext> &ctx, int, int, const Gtk::SelectionData &d, guint, guint time) {
            const std::string path = d.get_data_as_string();
            if (!path.empty() && path.find(':') == std::string::npos) {
                editor_.edit("Move to folder", [path, folder](Project &p) { return p.move_media_to_folder(path, folder); });
            }
            ctx->drag_finish(true, false, time);
        });
}

Gtk::Widget *MediaBin::make_folder_tile(const MediaFolder &f) {
    auto *ev = Gtk::manage(new Gtk::EventBox());
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    auto *name = Gtk::manage(new Gtk::Label("📁 " + f.name));
    name->set_ellipsize(Pango::ELLIPSIZE_END);
    name->set_max_width_chars(compact_ ? 8 : 14);
    box->pack_start(*name, Gtk::PACK_SHRINK);
    ev->add(*box);
    ev->set_tooltip_text("Open folder " + f.name);
    const int id = f.id;
    ev->signal_button_press_event().connect([this, id](GdkEventButton *e) {
        if (e->button == 3) {
            folder_menu(id, e);
            return true;
        }
        if (e->button == 1 && e->type == GDK_2BUTTON_PRESS) {
            folder_ = id;
            signature_.clear();
            rebuild();
            return true;
        }
        return false;
    });
    make_folder_drop(*ev, id);
    return ev;
}

Gtk::Widget *MediaBin::make_list_row(const MediaItem &m) {
    auto *ev = Gtk::manage(new Gtk::EventBox());
    auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    auto *star = Gtk::manage(new Gtk::Label(m.favorite ? "★" : "☆"));
    auto *dot = Gtk::manage(new Gtk::Label());
    static const char *kLabelCss[] = {"#8b929a", "#db3838", "#eb8530", "#e6c72e", "#47b352", "#3d7adb", "#9e57c7", "#8c8c94"};
    const int li = std::clamp(m.label, 0, 7);
    dot->set_markup(std::string("<span foreground=\"") + kLabelCss[li] + "\">●</span>");
    auto *text = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 1));
    auto *name = Gtk::manage(new Gtk::Label(m.name));
    name->set_ellipsize(Pango::ELLIPSIZE_END);
    name->set_xalign(0);
    std::string meta = m.type == MediaType::Image ? "Picture" : m.type == MediaType::Audio ? "Audio" : "Video";
    if (m.duration)
        meta += "  " + short_time(m.duration);
    if (m.width)
        meta += "  " + std::to_string(m.width) + "×" + std::to_string(m.height);
    auto *info = Gtk::manage(new Gtk::Label(meta));
    info->set_xalign(0);
    info->set_ellipsize(Pango::ELLIPSIZE_END);
    info->get_style_context()->add_class("dim-label");
    text->pack_start(*name, Gtk::PACK_SHRINK);
    text->pack_start(*info, Gtk::PACK_SHRINK);
    row->set_margin_top(3);
    row->set_margin_bottom(3);
    row->pack_start(*star, Gtk::PACK_SHRINK);
    row->pack_start(*dot, Gtk::PACK_SHRINK);
    row->pack_start(*text, Gtk::PACK_EXPAND_WIDGET);
    ev->add(*row);
    const std::string path = m.path;
    make_draggable(*ev, path);
    ev->signal_button_press_event().connect([this, path](GdkEventButton *e) {
        if (e->button == 3) {
            selected_ = path;
            tile_menu(path, e);
            return true;
        }
        if (e->button == 1 && e->type == GDK_2BUTTON_PRESS) {
            signal_activate.emit(path);
            return true;
        }
        selected_ = path;
        return false;
    });
    return ev;
}

void MediaBin::folder_menu(int id, GdkEventButton *e) {
    for (auto *w : menu_.get_children())
        menu_.remove(*w);
    auto *open = Gtk::manage(new Gtk::MenuItem("_Open", true));
    open->signal_activate().connect([this, id] {
        folder_ = id;
        signature_.clear();
        rebuild();
    });
    menu_.append(*open);
    auto *ren = Gtk::manage(new Gtk::MenuItem("_Rename…", true));
    ren->signal_activate().connect([this, id] { prompt_rename_folder(id); });
    menu_.append(*ren);
    auto *del = Gtk::manage(new Gtk::MenuItem("_Delete folder", true));
    del->signal_activate().connect([this, id] {
        editor_.edit("Delete folder", [id](Project &p) { return p.delete_folder(id); });
        if (folder_ == id)
            folder_ = 0;
    });
    menu_.append(*del);
    menu_.show_all();
    if (!menu_.get_attach_widget())
        menu_.attach_to_widget(*this);
    menu_.popup_at_pointer(reinterpret_cast<GdkEvent *>(e));
}

void MediaBin::prompt_new_folder() {
    Gtk::Dialog dlg("New folder", true);
    if (auto *win = dynamic_cast<Gtk::Window *>(get_toplevel()))
        dlg.set_transient_for(*win);
    dlg.set_position(Gtk::WIN_POS_CENTER_ON_PARENT);
    dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    dlg.add_button("_Create", Gtk::RESPONSE_OK);
    Gtk::Entry entry;
    entry.set_text("Folder");
    entry.set_activates_default(true);
    dlg.set_default_response(Gtk::RESPONSE_OK);
    dlg.get_content_area()->pack_start(entry, Gtk::PACK_SHRINK);
    dlg.show_all();
    if (dlg.run() != Gtk::RESPONSE_OK)
        return;
    const std::string name = entry.get_text();
    const int parent = folder_;
    editor_.edit("New folder", [name, parent](Project &p) { return p.add_folder(name, parent) != 0; });
}

void MediaBin::prompt_rename_folder(int id) {
    const MediaFolder *f = editor_.project.folder(id);
    if (!f)
        return;
    Gtk::Dialog dlg("Rename folder", true);
    if (auto *win = dynamic_cast<Gtk::Window *>(get_toplevel()))
        dlg.set_transient_for(*win);
    dlg.set_position(Gtk::WIN_POS_CENTER_ON_PARENT);
    dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    dlg.add_button("_Rename", Gtk::RESPONSE_OK);
    Gtk::Entry entry;
    entry.set_text(f->name);
    entry.set_activates_default(true);
    dlg.set_default_response(Gtk::RESPONSE_OK);
    dlg.get_content_area()->pack_start(entry, Gtk::PACK_SHRINK);
    dlg.show_all();
    if (dlg.run() != Gtk::RESPONSE_OK)
        return;
    const std::string name = entry.get_text();
    editor_.edit("Rename folder", [id, name](Project &p) { return p.rename_folder(id, name); });
}
