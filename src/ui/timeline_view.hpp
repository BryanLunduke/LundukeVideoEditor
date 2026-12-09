// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The timeline: real GTK widgets for the track headers (name, show/hide,
// lock, mute, solo, volume) beside one cairo canvas that draws the ruler,
// clips, thumbnails, waveforms, crossfades, markers, the playhead and the
// snap guide, and handles every drag: move, trim, ripple trim, razor split,
// audio volume, and drops from the media bin or the file manager.

#include "../editor.hpp"

#include <gtkmm.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

class TimelineView : public Gtk::Box {
public:
    explicit TimelineView(Editor &editor);
    ~TimelineView() override;

    enum class Tool { Select, Razor };
    void set_tool(Tool t);
    Tool tool() const { return tool_; }
    bool snapping = true;
    bool ripple = false;
    bool linked = true;  // drag linked clips together

    // Zoom: pixels per second.
    double zoom() const { return pps_; }
    void set_zoom(double pps, double anchor_seconds = -1);
    void zoom_to_fit();
    void ensure_visible(lve::Micros t);
    // Time under the pointer last seen (for drops and menus).
    lve::Micros pointer_time() const { return pointer_time_; }
    void refresh();  // redraw (thumbnails or waveforms changed)

    sigc::signal<void(lve::Micros)> signal_seek;  // the user moved the playhead
    sigc::signal<void(int, GdkEventButton *)> signal_clip_menu;
    sigc::signal<void(int)> signal_clip_activate;  // double click
    sigc::signal<void(std::vector<std::string>, lve::Micros, int)> signal_drop;  // files, time, track
    sigc::signal<void(double)> signal_zoom_changed;
    sigc::signal<void(std::string)> signal_hint;  // status text

    static constexpr const char *kMediaTarget = "LVE_MEDIA_PATH";

private:
    struct Row {
        int track = 0;
        int y = 0, h = 0;
        std::string short_name;
    };
    bool fit_pending_ = false;
    enum class Drag { None, Scrub, Move, TrimIn, TrimOut, Volume };

    void layout();
    void rebuild_headers();
    void sync_headers();
    const Row *row_at(int y) const;
    const Row *row_of(int track) const;
    int clip_at(double x, int y, int *edge) const;  // edge: -1 left, 1 right, 0 body
    double x_of(lve::Micros t) const;
    lve::Micros time_at(double x) const;
    lve::Micros snap(lve::Micros t, const std::vector<int> &exclude, bool *snapped);
    std::string short_name(const lve::Track &t) const;

    bool on_draw_canvas(const Cairo::RefPtr<Cairo::Context> &cr);
    void draw_ruler(const Cairo::RefPtr<Cairo::Context> &cr, int w);
    void draw_clip(const Cairo::RefPtr<Cairo::Context> &cr, const lve::Track &t, const lve::Clip &c, const Row &r,
                   int track_index);
    bool on_press(GdkEventButton *e);
    bool on_release(GdkEventButton *e);
    bool on_motion(GdkEventMotion *e);
    bool on_scroll(GdkEventScroll *e);
    bool on_leave(GdkEventCrossing *e);
    void on_drop(const Glib::RefPtr<Gdk::DragContext> &ctx, int x, int y, const Gtk::SelectionData &data,
                 guint info, guint time);
    bool on_drag_motion_canvas(const Glib::RefPtr<Gdk::DragContext> &ctx, int x, int y, guint time);
    void apply_drag(double x, int y, guint state);
    Glib::RefPtr<Gdk::Pixbuf> thumbs_for(const std::string &path, lve::ThumbStrip &info);
    void update_scroll();

    Editor &editor_;
    Tool tool_ = Tool::Select;
    double pps_ = 40;  // pixels per second
    lve::Micros pointer_time_ = 0;

    Gtk::ScrolledWindow vscroll_;
    Gtk::Box hbar_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Label hspacer_;
    Gtk::Box outer_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Box headers_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Label time_label_;
    Gtk::Box right_{Gtk::ORIENTATION_VERTICAL};
    Gtk::DrawingArea canvas_;
    Gtk::Scrollbar hscroll_;
    Glib::RefPtr<Gtk::Adjustment> hadj_;
    std::vector<Row> rows_;
    std::string header_signature_;
    struct HeaderWidgets {
        int track = 0;
        Gtk::ToggleButton *eye = nullptr, *lock = nullptr, *mute = nullptr, *solo = nullptr;
        Gtk::Scale *volume = nullptr;
        Gtk::Label *title = nullptr;
    };
    std::vector<HeaderWidgets> header_widgets_;
    std::vector<std::unique_ptr<Gtk::Widget>> header_owned_;
    bool syncing_ = false;

    // Drag state.
    Drag drag_ = Drag::None;
    int drag_clip_ = 0;
    double drag_x0_ = 0;
    int drag_y0_ = 0;
    lve::Project drag_base_;
    bool drag_started_ = false;
    lve::Micros snap_guide_ = -1;
    std::string snap_label_;
    int hover_clip_ = 0;
    int hover_edge_ = 0;
    int drop_track_ = 0;
    lve::Micros drop_time_ = -1;

    std::map<std::string, std::pair<Glib::RefPtr<Gdk::Pixbuf>, lve::ThumbStrip>> thumbs_;
    std::map<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> peaks_;
    sigc::connection playhead_conn_, changed_conn_, media_conn_, selection_conn_;
};
