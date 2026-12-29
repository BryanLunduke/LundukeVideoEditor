// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The timeline: real GTK widgets for the track headers (name, show/hide,
// lock, mute, solo, volume) beside one cairo canvas that draws the ruler,
// clips, thumbnails, waveforms, crossfades, markers, the playhead and the
// snap guide, and handles every drag: move, trim, ripple trim, razor split,
// audio volume, and drops from the media bin or the file manager.

#include "../editor.hpp"
#include "../engine/minimap.hpp"

#include <gtkmm.h>

#include "lru_cache.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

class TimelineView : public Gtk::Box {
public:
    // Review-1 V3: the height that shows every picture track and the
    // first audio track in full (ruler and scrollbar included).
    int height_to_first_audio() const;
    // Height that shows every track in full (ruler and scrollbar included).
    int height_for_tracks() const;
    explicit TimelineView(Editor &editor);
    ~TimelineView() override;

    // Trim (FW7): drag a cut between two clips to roll it, a clip's body
    // to slip its content, Shift-drag a body to slide it between its
    // neighbours.
    enum class Tool { Select, Razor, Trim };
    void set_tool(Tool t);
    Tool tool() const { return tool_; }
    bool snapping = true;
    bool ripple = false;
    bool linked = true;  // drag linked clips together

    // Zoom: pixels per second.
    double zoom() const { return pps_; }
    // Animated (about 150 ms) unless animate is false or animations are off.
    void set_zoom(double pps, double anchor_seconds = -1, bool animate = true);
    void zoom_to_fit();
    void ensure_visible(lve::Micros t);
    // Time under the pointer last seen (for drops and menus).
    lve::Micros pointer_time() const { return pointer_time_; }
    void refresh();  // redraw (thumbnails or waveforms changed)
    // Queue a draw of the canvas, ruler and track headers after a pane move.
    void repaint();
    // Visible timeline times and the media files of clips in that range.
    void visible_range(lve::Micros &a, lve::Micros &b) const;
    std::set<std::string> visible_media() const;
    // Tests: cache occupancy and work counters.
    bool thumb_cached(const std::string &path) const { return thumbs_.contains(path); }
    bool peaks_cached(const std::string &path) const { return peaks_.count(path) != 0; }
    bool clip_body_cached(int clip_id) const;
    int clip_body_builds() const { return clip_body_builds_; }
    int ruler_layout_count() const { return int(ruler_layouts_.size()); }
    void drop_label_layouts() { invalidate_label_layouts(); }
    int marker_layout_count() const { return int(marker_layouts_.size()); }
    int snap_rebuilds() const { return snap_rebuilds_; }
    // Tests: last painted heavy-cache colour for a clip (0 none, 1 missing, 2 running, 3 ready).
    int render_bar_state(int clip_id) const;
    void reset_perf_counters() {
        clip_body_builds_ = 0;
        snap_rebuilds_ = 0;
    }
    void prefetch_clip_bodies();
    lve::Micros snap_for_test(lve::Micros t);
    // Minimap mapping (the overview strip above the tracks).
    lve::MinimapMap minimap_map() const;
    void minimap_pan_to(double x);
    void minimap_zoom_to(double left, double right);
    // Esc: drop a clip move, trim or volume drag in progress (the caller
    // puts the project back). True if there was one.
    bool cancel_drag();

    sigc::signal<void(lve::Micros)> signal_seek;  // the user moved the playhead
    // FW7 two-up trim view: the two frames either side of the edit being
    // made (timeline times, labels), and its end.
    sigc::signal<void(lve::Micros, lve::Micros, std::string, std::string)> signal_trim_view;
    sigc::signal<void()> signal_trim_view_end;
    // FW7 numeric trim: roll / slip / slide the last trim target (or slip
    // the selected clip) by a number of frames. False with a reason.
    bool trim_by_frames(int frames, std::string *what);
    std::string trim_target_name() const;
    sigc::signal<void(int, GdkEventButton *)> signal_clip_menu;
    // Right-click a keyframe diamond: clip id, keyframe timeline time.
    sigc::signal<void(int, lve::Micros, GdkEventButton *)> signal_key_menu;
    // Right-click an empty gap on a track: track id, time in the gap.
    sigc::signal<void(int, lve::Micros, GdkEventButton *)> signal_gap_menu;
    sigc::signal<void(int)> signal_clip_activate;  // double click
    sigc::signal<void(std::vector<std::string>, lve::Micros, int)> signal_drop;  // files, time, track
    sigc::signal<void(double)> signal_zoom_changed;
    sigc::signal<void()> signal_view_changed;  // scroll or zoom: on-screen clips changed
    sigc::signal<void(std::string)> signal_hint;  // status text
    bool has_key_selection() const { return key_clip_ > 0 && key_time_ >= 0; }
    int key_clip() const { return key_clip_; }
    lve::Micros key_time() const { return key_time_; }
    const std::string &key_prop() const { return key_prop_; }
    void clear_key_selection();
    // Drop an in-progress drag so a sequence switch cannot restore the old snapshot.
    void abort_drag();
    void set_compact(bool on);
    // Tests: pretend a clip drag is underway from the current project.
    void begin_test_drag(int clip_id);
    // Jump the playhead to the previous (-1) or next (+1) keyframe on the
    // selected clip. False if there is none.
    bool jump_key(int dir);
    bool delete_selected_key();
    bool add_key_at_playhead();
    bool add_key_at(int clip, lve::Micros t);
    // A title or transition dragged from the bin: id ("title:<preset>",
    // "transition:<type>"), time, track, and for transitions the clip whose
    // cut it landed on (0 if none).
    sigc::signal<void(std::string, lve::Micros, int, int)> signal_item_drop;

    static constexpr const char *kMediaTarget = "LVE_MEDIA_PATH";

private:
    struct Row {
        int track = 0;
        int y = 0, h = 0;
        std::string short_name;
    };
    bool fit_pending_ = false;
    bool compact_ = false;
    enum class Drag { None, Scrub, Move, TrimIn, TrimOut, Volume, Box, MoveMany, FadeIn, FadeOut, VolPoint, Key, Roll, Slip, Slide };
    // The last roll / slip / slide target (for numeric trims).
    Drag trim_mode_ = Drag::None;
    int trim_clip_ = 0;
    void emit_trim_view(const lve::Project &p, Drag mode, int clip);

    void layout();
    void rebuild_headers();
    void sync_headers();
    const Row *row_at(int y) const;
    const Row *row_of(int track) const;
    int clip_at(double x, int y, int *edge) const;  // edge: -1 left, 1 right, 0 body
    // A fade handle (top corner knob) under the pointer: the clip, and
    // side -1 for the fade in, 1 for the fade out.
    int fade_handle_at(double x, int y, int *side) const;
    // Volume points on audio clips: the line's y for a gain, the point
    // under the pointer (index into the clip's "volume" keys), and the
    // line itself under the pointer.
    void volume_band(const Row &r, double *top, double *height) const;
    int volume_point_at(double x, int y, int *index) const;
    int volume_line_at(double x, int y) const;
    int drag_key_ = -1;
    // Picture keyframe diamond under the pointer: clip id, timeline time.
    int key_diamond_at(double x, int y, lve::Micros *kt) const;
    int key_clip_ = 0;
    lve::Micros key_time_ = -1;
    std::string key_prop_;  // empty = every property at that time; "volume" for a volume point
    lve::Micros drag_key_from_ = -1;
    // Where a clip's fade handles sit.
    void fade_handles(const lve::Clip &c, const Row &r, double *in_x, double *out_x, double *cy) const;
    double x_of(lve::Micros t) const;
    lve::Micros time_at(double x) const;
    lve::Micros snap(lve::Micros t, const std::vector<int> &exclude, bool *snapped);
    void capture_snap_points(const std::vector<int> &exclude);
    std::string short_name(const lve::Track &t) const;

    bool on_draw_canvas(const Cairo::RefPtr<Cairo::Context> &cr);
    void draw_layer(const Cairo::RefPtr<Cairo::Context> &cr, int w, int h);
    void draw_overlay(const Cairo::RefPtr<Cairo::Context> &cr, int w, int h);
    void redraw();  // anything but the playhead changed
    struct LayerKey {
        std::uint64_t revision = 0;
        double pps = 0, scroll = 0;
        int w = 0, h = 0, scale = 0;
        bool operator==(const LayerKey &o) const {
            return revision == o.revision && pps == o.pps && scroll == o.scroll && w == o.w && h == o.h &&
                   scale == o.scale;
        }
    };
    LayerKey layer_key_;
    Cairo::RefPtr<Cairo::Surface> layer_;
    Glib::RefPtr<Pango::Layout> playhead_layout_;
    std::map<std::string, Glib::RefPtr<Pango::Layout>> ruler_layouts_;
    std::map<std::string, Glib::RefPtr<Pango::Layout>> marker_layouts_;
    int layout_scale_ = 0;
    void invalidate_label_layouts();
    std::string playhead_tc_;
    bool layer_dirty_ = true;
    bool shimmer_pending_ = false;
    void draw_ruler(const Cairo::RefPtr<Cairo::Context> &cr, int w);
    void draw_render_bar(const Cairo::RefPtr<Cairo::Context> &cr, int w);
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
    Cairo::RefPtr<Cairo::Surface> thumbs_for(const std::string &path, lve::ThumbStrip &info);
    void update_scroll();
    void apply_zoom(double pps, double anchor);
    int cut_clip_near(double x, int y) const;
    void draw_empty(const Cairo::RefPtr<Cairo::Context> &cr, int w, int h);
    void rename_marker(std::size_t index, double x);
    int marker_flag_at(double x, double y) const;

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
    Gtk::DrawingArea minimap_;
    Gtk::Scrollbar hscroll_;
    bool on_minimap_draw(const Cairo::RefPtr<Cairo::Context> &cr);
    bool on_minimap_press(GdkEventButton *e);
    bool on_minimap_release(GdkEventButton *e);
    bool on_minimap_motion(GdkEventMotion *e);
    enum class MiniDrag { None, Pan, Left, Right };
    MiniDrag mini_drag_ = MiniDrag::None;
    double mini_x0_ = 0;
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
    std::vector<lve::Micros> snap_cache_;
    std::vector<int> snap_exclude_;
    std::uint64_t snap_rev_ = 0;
    bool snap_from_drag_ = false;
    int snap_rebuilds_ = 0;
    std::string snap_label_;
    int hover_clip_ = 0;
    int hover_edge_ = 0;
    int hover_key_clip_ = 0;
    int drop_track_ = 0;
    lve::Micros drop_time_ = -1;

    // Zoom animation and the settle ring after a drop.
    double zoom_from_ = 0, zoom_to_ = 0, zoom_anchor_ = 0;
    gint64 zoom_t0_ = 0;
    guint zoom_tick_ = 0;
    int settle_clip_ = 0;
    gint64 settle_t0_ = 0;
    guint settle_tick_ = 0;
    // Selection ring fade-in and playhead glide on a ruler click (about 150 ms).
    gint64 sel_t0_ = 0;
    guint sel_tick_ = 0;
    double glide_from_ = -1;  // seconds
    gint64 glide_t0_ = 0;
    guint glide_tick_ = 0;
    void start_tick(guint &tick, gint64 &t0, int ms);
    std::map<std::string, gint64> thumb_ready_;  // when each filmstrip first appeared (fade-in)
    gint64 thumb_t0_ = 0;
    guint thumb_tick_ = 0;
    double thumb_alpha(const std::string &path) const;
    lve::Micros drag_orig_start_ = -1;
    // Drag box (rubber band) on empty space, in canvas pixels.
    double box_x0_ = 0, box_y0_ = 0, box_x1_ = 0, box_y1_ = 0;
    std::vector<int> box_before_;  // selection before the box (Ctrl adds to it)
    void update_box_selection(guint state);
    // Clips (not partners) moved together by a multi-select drag.
    std::vector<int> drag_many_;
    int drag_orig_track_ = 0;
    std::string drag_bubble_;
    std::string drop_item_;  // payload of a bin drag over the canvas
    Gtk::Popover marker_pop_;
    Gtk::Entry marker_entry_;
    int marker_index_ = -1;
    std::vector<std::pair<double, double>> marker_flags_;  // x, width of each drawn flag
    std::map<int, int> render_bar_;  // clip id -> last painted HeavyCache

    Glib::RefPtr<Gtk::GestureZoom> pinch_;  // touchpad pinch zooms like Ctrl+scroll
    double pinch_base_ = 0;
    LruCache<std::string, std::pair<Cairo::RefPtr<Cairo::Surface>, lve::ThumbStrip>> thumbs_{0, std::size_t(64) << 20};
    struct ClipBody {
        Cairo::RefPtr<Cairo::Surface> surface;
        double pps = 0, cw = 0, h = 0;
        std::uint64_t sig = 0;
        int alpha_q = 100;
        bool ready = false;
    };
    std::map<int, ClipBody> clip_bodies_;
    std::uint64_t clip_body_sig(const lve::Clip &c, const lve::Track &t, double cw, double h, int alpha_q,
                                int audio_index) const;
    int clip_body_builds_ = 0;
    std::map<std::string, std::uint64_t> media_gen_;
    bool zoom_preview_ = false;
    std::map<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> peaks_;
    sigc::connection playhead_conn_, changed_conn_, media_conn_, selection_conn_, render_tick_;
    sigc::connection focus_conn_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    mutable std::map<std::string, bool> offline_;  // path -> missing
    bool is_offline(const std::string &path) const;
    double last_playhead_x_ = -1;
    Cairo::RefPtr<Cairo::Surface> mini_layer_;
    std::uint64_t mini_rev_ = 0;
    int mini_w_ = 0, mini_h_ = 0;
    void invalidate_playhead(double old_x, double new_x);
};
