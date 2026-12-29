// SPDX-License-Identifier: GPL-3.0-or-later
#include "main_window.hpp"

#include "engine/audio_sync.hpp"
#include "engine/captions.hpp"
#include "engine/export_queue.hpp"
#include "engine/tracker.hpp"

#include "engine/effects.hpp"
#include "engine/interchange.hpp"
#include "engine/grade.hpp"
#include "engine/history.hpp"
#include "engine/overlay_render.hpp"
#include "engine/project_io.hpp"
#include "engine/samples.hpp"
#include "ui/glyphs.hpp"
#include "ui/render_util.hpp"
#include "ui/source_monitor.hpp"
#include "ui/theme.hpp"
#include "ui/ui_util.hpp"
#include "ui/widgets.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <cstdarg>
#include <cstring>
#include <fstream>
#include <random>
#include <thread>

#include <glib/gstdio.h>

#ifndef LVE_VERSION
#define LVE_VERSION "1.1.0"
#endif

using namespace lve;
using Clock = std::chrono::steady_clock;

namespace {

// "1 file", "3 files" (U3: no more "file(s)").
std::string count_of(std::size_t n, const std::string &one, const std::string &many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

// A friendlier line for import and open failures; the library's own words
// stay as the details.
std::string import_problem(const std::string &name, const std::string &error) {
    if (error.find("Invalid data") != std::string::npos || error.find("no video stream") != std::string::npos ||
        error.find("no audio") != std::string::npos)
        return name + ": not a video, sound or picture file this editor can read (" + error + ")";
    if (error.find("No such file") != std::string::npos)
        return name + ": the file is not there any more";
    if (error.find("Permission denied") != std::string::npos)
        return name + ": you don't have permission to read it";
    return name + ": " + error;
}

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

long rss_kb(const char *key) {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind(key, 0) == 0)
            return std::atol(line.c_str() + std::strlen(key));
    return 0;
}

struct Summary {
    double median = 0, p95 = 0, max = 0;
};
Summary summarize(std::vector<double> v) {
    Summary s;
    if (v.empty())
        return s;
    std::sort(v.begin(), v.end());
    s.median = v[v.size() / 2];
    s.p95 = v[std::min(v.size() - 1, std::size_t(v.size() * 0.95))];
    s.max = v.back();
    return s;
}


bool is_text_widget(Gtk::Widget *w) {
    return w && (GTK_IS_EDITABLE(w->gobj()) || GTK_IS_TEXT_VIEW(w->gobj()));
}

// GtkPaned handles sit between the panes, so a split computed from the
// window width alone leaves the inspector about 10 px short.
int paned_handle_width(Gtk::Paned &p) {
    if (auto win = p.get_handle_window()) {
        const int hw = win->get_width();
        if (hw > 0)
            return hw;
    }
    return 5;
}

}  // namespace

MainWindow::MainWindow(WindowOptions options) : opt_(std::move(options)) {
    set_title("Lunduke Video Editor");
    set_default_size(1440, 900);
    set_icon_name("org.lunduke.LundukeVideoEditor");
    // A fresh window prefers 1440×900, but an 800×600 screen must still get
    // a fully on-screen editor rather than a clipped larger default. Leave
    // room for the title bar: set_default_size is the client area.
    if (auto display = Gdk::Display::get_default()) {
        if (auto mon = display->get_primary_monitor()) {
            Gdk::Rectangle wa;
            mon->get_workarea(wa);
            if (wa.get_width() > 0 && wa.get_height() > 0)
                set_default_size(std::min(1440, std::max(640, wa.get_width() - 2)),
                                 std::min(900, std::max(480, wa.get_height() - 28)));
        }
    }

    if (opt_.open.empty())
        editor_.reset();

    bin_ = std::make_unique<MediaBin>(editor_);
    preview_ = std::make_unique<PreviewPanel>(editor_);
    preview_->set_size_request(-1, 140);
    // PF1: the remembered proxy choices.
    preview_->engine().set_use_proxies(app_settings::get_int("use_proxies", 1) != 0);
    editor_.analyzer.set_proxies(app_settings::get_int("use_proxies", 1) != 0);
    editor_.analyzer.set_proxy_divisor(app_settings::get_int("proxy_divisor", 2));
    inspector_ = std::make_unique<Inspector>(editor_);
    timeline_ = std::make_unique<TimelineView>(editor_);

    build_actions();
    build_menu();
    build_toolbar();
    build_timeline_bar();

    root_.pack_start(menubar_, Gtk::PACK_SHRINK);
    toolbar_scroll_.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);
    toolbar_scroll_.set_min_content_width(160);
    toolbar_scroll_.set_min_content_height(34);
    toolbar_scroll_.set_propagate_natural_height(true);
    toolbar_scroll_.add(toolbar_);
    toolbar_row_.pack_start(toolbar_scroll_, Gtk::PACK_EXPAND_WIDGET);
    root_.pack_start(toolbar_row_, Gtk::PACK_SHRINK);
    bin_->set_size_request(200, -1);
    bin_->set_compact(true);
    // FW6: the source monitor sits left of the timeline's viewer, hidden
    // until a file is opened in it.
    source_ = std::make_unique<SourceMonitor>();
    source_->set_no_show_all(true);
    source_->set_size_request(280, -1);
    source_->signal_edit.connect([this](bool overwrite) { cmd_source_edit(overwrite); });
    // One viewer plays at a time.
    source_->signal_play.connect([this] {
        source_->set_volume(preview_->engine().monitor_volume());  // the viewer's monitor level
        if (preview_->engine().playing())
            preview_->pause();
    });
    preview_->on_play = [this] {
        if (source_ && source_->playing())
            source_->pause();
    };
    source_->signal_closed.connect([this] {
        // Give the bin and the inspector back the room the monitor took.
        if (saved_bin_w_ >= 0) {
            const int bin = saved_bin_w_, right = saved_right_w_;
            saved_bin_w_ = saved_right_w_ = -1;
            auto alive = alive_;
            Glib::signal_idle().connect_once([this, alive, bin, right] {
                if (!alive || !*alive)
                    return;
                top_left_.set_position(bin);
                top_right_.set_position(right);
            });
        }
        update_actions();
    });
    monitors_.pack1(*source_, false, false);
    monitors_.pack2(*preview_, true, false);
    top_right_.pack1(monitors_, true, false);
    inspector_scroll_.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    inspector_scroll_.set_min_content_width(220);
    inspector_scroll_.set_min_content_height(80);
    inspector_scroll_.set_propagate_natural_width(false);
    inspector_scroll_.set_propagate_natural_height(false);
    inspector_scroll_.add(*inspector_);
    top_right_.pack2(inspector_scroll_, true, true);
    bin_scroll_.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    bin_scroll_.set_min_content_width(200);
    bin_scroll_.set_min_content_height(80);
    bin_scroll_.set_propagate_natural_width(false);
    bin_scroll_.set_propagate_natural_height(false);
    bin_scroll_.add(*bin_);
    top_left_.pack1(bin_scroll_, true, true);
    top_left_.pack2(top_right_, true, true);
    top_left_.set_size_request(-1, 140);
    timeline_bar_scroll_.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);
    timeline_bar_scroll_.set_min_content_width(160);
    timeline_bar_scroll_.set_min_content_height(34);
    timeline_bar_scroll_.set_propagate_natural_height(true);
    timeline_bar_scroll_.add(timeline_bar_);
    timeline_box_.pack_start(timeline_bar_scroll_, Gtk::PACK_SHRINK);
    timeline_box_.pack_start(*timeline_, Gtk::PACK_EXPAND_WIDGET);
    timeline_box_.set_size_request(-1, 160);
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{bin_.get(), preview_.get(), inspector_.get(), &timeline_box_})
        w->get_style_context()->add_class("lve-panel");
    vertical_.pack1(top_left_, true, true);
    vertical_.pack2(timeline_box_, true, true);
    root_.pack_start(vertical_, Gtk::PACK_EXPAND_WIDGET);
    status_.get_style_context()->add_class("lve-status");
    status_left_.set_xalign(0);
    status_left_.set_ellipsize(Pango::ELLIPSIZE_END);
    status_right_.set_xalign(1);
    status_right_.set_ellipsize(Pango::ELLIPSIZE_START);
    status_right_.set_max_width_chars(48);
    status_.pack_start(status_left_, Gtk::PACK_EXPAND_WIDGET);
    status_.pack_end(status_right_, Gtk::PACK_SHRINK);
    status_.pack_end(export_chip_, Gtk::PACK_SHRINK);
    export_chip_.get_style_context()->add_class("link-like");
    export_chip_.set_no_show_all(true);
    export_chip_.signal_clicked().connect([this] {
        if (export_)
            export_->present();
    });
    root_.pack_start(status_, Gtk::PACK_SHRINK);
    window_overlay_.add(root_);
    add(window_overlay_);
    build_overlays();
    sample_done_.connect([this] {
        if (sample_thread_.joinable())
            sample_thread_.join();
        preview_->set_busy("");
        if (sample_result_.empty())
            hint("Could not make the sample project");
        else if (open_project(sample_result_))
            toast("Sample project ready. Press Space to play it.");
    });

    // Wiring.
    editor_.signal_file.connect([this] {
        update_title();
        update_actions();  // undo/redo after a drag ends
    });
    editor_.signal_changed.connect([this] {
        update_actions();
        // PF1 / 6A: on-screen clips first, then the rest of the timeline.
        prioritize_analysis();
    });
    editor_.signal_selection.connect([this] { update_actions(); });
    timeline_->signal_view_changed.connect([this] { prioritize_analysis(); });
    editor_.signal_playhead.connect([this](bool) { timeline_->ensure_visible(editor_.playhead()); });
    editor_.signal_media.connect([this] { update_status(); });
    timeline_->signal_seek.connect([this](Micros t) {
        preview_->seek(t);
    });
    timeline_->signal_hint.connect([this](const std::string &t) { hint(t); });
    timeline_->signal_trim_view.connect([this](Micros a, Micros b, const std::string &la, const std::string &lb) {
        preview_->show_two_up(a, b, la, lb);
    });
    timeline_->signal_trim_view_end.connect([this] { preview_->hide_two_up(); });
    timeline_->signal_clip_menu.connect(sigc::mem_fun(*this, &MainWindow::clip_menu));
    timeline_->signal_key_menu.connect(sigc::mem_fun(*this, &MainWindow::key_menu));
    timeline_->signal_gap_menu.connect(sigc::mem_fun(*this, &MainWindow::gap_menu));
    timeline_->signal_clip_activate.connect([this](int id) {
        const Clip *c = editor_.project.clip(id);
        if (c && c->kind == ClipKind::Text)
            inspector_->show_text_tab();
        else
            inspector_->show_clip_tab();
    });
    timeline_->signal_drop.connect([this](std::vector<std::string> files, Micros t, int track) {
        import_files(files, t, track, true);
    });
    timeline_->signal_zoom_changed.connect([this](double pps) {
        syncing_zoom_ = true;
        zoom_.set_value(std::log2(pps));
        syncing_zoom_ = false;
    });
    bin_->signal_import.connect([this] { cmd_import(); });
    preview_->signal_start.connect([this](const std::string &what) {
        if (what == "import")
            cmd_import();
        else if (what == "open")
            cmd_open();
        else if (what == "sample")
            cmd_sample();
        else if (what.rfind("recent:", 0) == 0 && confirm_discard())
            open_project(what.substr(7));
    });
    preview_->set_recent(editor_.recent());
    timeline_->signal_item_drop.connect([this](const std::string &id, Micros t, int track, int clip) {
        if (id.rfind("title:", 0) == 0) {
            preview_->seek(t);
            cmd_add_text(id.substr(6));
        } else if (id.rfind("transition:", 0) == 0) {
            TransitionType type = TransitionType::Crossfade;
            transition_from_key(id.substr(11), type);
            if (clip)
                cmd_transition(type, clip);
            else
                hint("Drop a transition onto a cut between two clips");
        }
        (void)track;
    });
    inspector_->signal_transition.connect([this](TransitionType type) { cmd_transition(type); });
    inspector_->signal_freeze.connect([this] { cmd_freeze(); });
    inspector_->signal_caption_style.connect([this] { cmd_caption_style(); });
    bin_->signal_activate.connect([this](const std::string &id) { place_from_bin(id); });
    bin_->signal_source.connect([this](const std::string &path) { open_source(path); });
    bin_->signal_locate.connect([this](const std::string &path) {
        if (locate_media(path)) {
            const auto rest = editor_.project.missing_media();
            if (!rest.empty())
                offer_relink(rest);
        }
    });
    bin_->signal_remove.connect([this](const std::string &path) { cmd_remove_media(path); });
    inspector_->signal_compare.connect([this](bool on) { preview_->set_compare(on); });
    preview_->signal_fullscreen.connect([this] { cmd_fullscreen(); });
    preview_->signal_edit_text.connect([this] { inspector_->show_text_tab(); });

    // Drops from the file manager anywhere on the bin import without placing.
    std::vector<Gtk::TargetEntry> uris = {Gtk::TargetEntry("text/uri-list")};
    bin_->drag_dest_set(uris, Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    bin_->signal_drag_data_received().connect(
        [this](const Glib::RefPtr<Gdk::DragContext> &ctx, int, int, const Gtk::SelectionData &d, guint, guint time) {
            std::vector<std::string> files;
            for (const auto &u : d.get_uris()) {
                try {
                    files.push_back(Glib::filename_from_uri(u));
                } catch (...) {
                }
            }
            ctx->drag_finish(!files.empty(), false, time);
            import_files(files, 0, 0, false);
        });

    if (!opt_.quality.empty())
        preview_->set_quality(opt_.quality);

    show_all_children();
    hide_overlays();
    apply_interface_mode();
    // Preferred minimum size is measured before the first allocation, so
    // start from the compact metrics that fit an 800×600 window.
    apply_compact_layout(800);
    if (!app_settings::get_bool("tour-seen", false) && opt_.bench_out.empty() && opt_.open.empty())
        {
            auto alive = alive_;
            Glib::signal_timeout().connect_once(
                [this, alive] {
                    if (alive && *alive)
                        show_tour(0);
                },
                600);
        }
    update_title();
    update_actions();
    update_status();
    // After the WM adds decorations, shrink the client so the whole window
    // stays inside an 800×600 work area and the status bar remains visible.
    auto alive_fit = alive_;
    auto fit_on_screen = [this, alive_fit] {
        if (!alive_fit || !*alive_fit)
            return;
        auto gdkwin = get_window();
        auto display = get_display();
        if (!gdkwin || !display)
            return;
        auto mon = display->get_monitor_at_window(gdkwin);
        if (!mon)
            mon = display->get_primary_monitor();
        if (!mon)
            return;
        Gdk::Rectangle wa, frame;
        mon->get_workarea(wa);
        gdkwin->get_frame_extents(frame);
        if (wa.get_width() <= 0 || wa.get_height() <= 0)
            return;
        int w = 0, h = 0;
        get_size(w, h);
        const int overflow_w = std::max(0, frame.get_x() + frame.get_width() - (wa.get_x() + wa.get_width())) +
                               std::max(0, wa.get_x() - frame.get_x());
        const int overflow_h = std::max(0, frame.get_y() + frame.get_height() - (wa.get_y() + wa.get_height())) +
                               std::max(0, wa.get_y() - frame.get_y());
        if (overflow_w > 0 || overflow_h > 0)
            resize(std::max(480, w - overflow_w), std::max(360, h - overflow_h));
        int x = 0, y = 0;
        get_position(x, y);
        gdkwin->get_frame_extents(frame);
        int nx = x, ny = y;
        if (frame.get_x() < wa.get_x())
            nx += wa.get_x() - frame.get_x();
        if (frame.get_y() < wa.get_y())
            ny += wa.get_y() - frame.get_y();
        if (frame.get_x() + frame.get_width() > wa.get_x() + wa.get_width())
            nx -= (frame.get_x() + frame.get_width()) - (wa.get_x() + wa.get_width());
        if (frame.get_y() + frame.get_height() > wa.get_y() + wa.get_height())
            ny -= (frame.get_y() + frame.get_height()) - (wa.get_y() + wa.get_height());
        if (nx != x || ny != y)
            move(nx, ny);
    };
    signal_map().connect([fit_on_screen] {
        Glib::signal_idle().connect_once(fit_on_screen);
        Glib::signal_timeout().connect_once(fit_on_screen, 80);
    });
    // Pane sizes follow the window the first time it is laid out.
    signal_size_allocate().connect([this](Gtk::Allocation &a) {
        apply_compact_layout(a.get_width());
        if (!panes_set_ && a.get_width() >= 600) {
            panes_set_ = true;
            restore_layout();
        } else if (panes_set_) {
            if (last_layout_width_ < 1400 && a.get_width() >= 1400)
                restore_layout();
            else
                clamp_panes();
        }
        last_layout_width_ = a.get_width();
        // 800×600 keeps the status bar; shorter windows still hide it so the
        // first tracks stay on screen.
        status_.set_visible(a.get_height() >= 560);
        if (preview_)
            preview_->set_short(a.get_height() < 640);
        if (a.get_height() < 700)
            timeline_box_.set_size_request(-1, a.get_height() <= 600 ? 168 : 280);
        else
            timeline_box_.set_size_request(-1, 160);
        // Short windows always keep the first tracks on screen. A fresh
        // launch with no saved divider also re-fits after a resize.
        if (panes_set_ && timeline_ && (use_default_split_ || a.get_height() < 700)) {
            auto alive = alive_;
            Glib::signal_idle().connect_once([this, alive] {
                if (!alive || !*alive)
                    return;
                apply_default_split();
                // GtkPaned can move the divider without painting the header,
                // ruler, preview, or timeline bar. Repaint after the new
                // allocation; a full refresh here can resize the canvas and
                // clear that paint.
                repaint_layout();
                layout_paint_timer_.disconnect();
                auto paint_alive = alive_;
                layout_paint_timer_ = Glib::signal_timeout().connect(
                    [this, paint_alive] {
                        if (!paint_alive || !*paint_alive)
                            return false;
                        repaint_layout();
                        return false;
                    },
                    220);
            });
        }
    });
    for (Gtk::Paned *pn : {&top_left_, &top_right_, &vertical_}) {
        pn->property_position().signal_changed().connect([this] {
            if (!panes_set_ || focus_mode_ || get_allocated_width() < 1400)
                return;
            layout_timer_.disconnect();
            auto alive = alive_;
            layout_timer_ = Glib::signal_timeout().connect([this, alive] {
                if (!alive || !*alive)
                    return false;
                save_layout();
                return false;
            }, 500);
        });
        // Double-click a divider: back to the default size.
        pn->signal_button_press_event().connect(
            [this, pn](GdkEventButton *e) {
                if (e->window == gtk_paned_get_handle_window(pn->gobj()) && pn == &vertical_)
                    use_default_split_ = false;
                if (e->type == GDK_2BUTTON_PRESS && e->window == gtk_paned_get_handle_window(pn->gobj())) {
                    reset_divider(*pn);
                    return true;
                }
                return false;
            },
            false);
    }

    autosave_ = Glib::signal_timeout().connect_seconds(sigc::mem_fun(*this, &MainWindow::autosave_tick), 60);
    auto status_alive = alive_;
    status_timer_ = Glib::signal_timeout().connect_seconds(
        [this, status_alive] {
            if (!status_alive || !*status_alive)
                return false;
            update_status();
            return true;
        },
        1);

    if (!opt_.open.empty()) {
        if (!open_project(opt_.open))
            editor_.reset();
    }
    if (opt_.bench_out.empty() && !opt_.no_recovery)
        {
            auto alive = alive_;
            Glib::signal_idle().connect_once([this, alive] {
                if (alive && *alive)
                    check_recovery();
            });
        }

    if (!opt_.bench_out.empty()) {
        bench_file_ = std::fopen(opt_.bench_out.c_str(), "w");
        auto bench_alive = alive_;
        Glib::signal_timeout().connect(
            [this, bench_alive] {
                if (!bench_alive || !*bench_alive)
                    return false;
                // Wait for thumbnails, peaks and proxies before measuring.
                if (bench_phase_ < 0) {
                    if (editor_.analyzer.status().queued > 0)
                        return true;
                    bench_phase_ = 0;
                    bench_tick_ = 0;
                    bench_log("project: %s (%dx%d, %.2f fps, %s)\n", editor_.display_name().c_str(),
                              editor_.project.width, editor_.project.height, editor_.project.fps(),
                              format_time(editor_.project.duration(), editor_.project.fps()).c_str());
                }
                bench_step();
                return bench_phase_ >= 0;
            },
            100);
    }
}

MainWindow::~MainWindow() {
    if (alive_)
        *alive_ = false;
    autosave_.disconnect();
    toast_timer_.disconnect();
    layout_timer_.disconnect();
    layout_paint_timer_.disconnect();
    if (sample_thread_.joinable())
        sample_thread_.join();
    status_timer_.disconnect();
    if (bench_file_)
        std::fclose(bench_file_);
    export_.reset();
    // The preview threads read the project: stop them before the editor goes.
    preview_.reset();
}

// ---------------------------------------------------------------- actions

void MainWindow::add_action(const std::string &name, const sigc::slot<void()> &fn) {
    actions_->add_action(name, fn);
}

void MainWindow::enable(const std::string &name, bool on) {
    auto a = Glib::RefPtr<Gio::SimpleAction>::cast_dynamic(actions_->lookup_action(name));
    if (a)
        a->set_enabled(on);
}

void MainWindow::build_actions() {
    actions_ = Gio::SimpleActionGroup::create();
    add_action("new", [this] { cmd_new(); });
    add_action("open", [this] { cmd_open(); });
    add_action("save", [this] { cmd_save(); });
    add_action("save-as", [this] { cmd_save_as(); });
    add_action("import", [this] { cmd_import(); });
    add_action("export", [this] { cmd_export(); });
    add_action("export-again", [this] { cmd_export_again(); });
    add_action("export-queue", [this] { cmd_export_queue(); });
    add_action("track-motion", [this] { cmd_track_motion(); });
    add_action("project-settings", [this] { cmd_project_settings(); });
    add_action("quit", [this] {
        if (confirm_quit()) {
            closing_ = true;
            editor_.remove_autosave();
            hide();
        }
    });
    add_action("undo", [this] { editor_.undo(); });
    add_action("redo", [this] { editor_.redo(); });
    add_action("split", [this] { cmd_split(); });
    add_action("freeze", [this] { cmd_freeze(); });
    add_action("captions-import", [this] { cmd_captions_import(); });
    add_action("captions-export", [this] { cmd_captions_export(); });
    add_action("caption-add", [this] { cmd_caption_add(); });
    add_action("caption-style", [this] { cmd_caption_style(); });
    add_action("voice-over", [this] { cmd_voice_over(); });
    add_action("captions-toggle", [this] {
        const int ct = caption_track(editor_.project);
        if (!ct)
            return;
        bool now = false;
        editor_.edit("Show captions", [&](Project &p) {
            Track *t = p.track(ct);
            t->hidden = !t->hidden;
            now = !t->hidden;
            return true;
        });
        hint(now ? "Captions shown (and burned into exports)" : "Captions hidden (left out of exports)");
    });
    for (int pc : {25, 50, 75, 100, 150, 200, 400})
        add_action("speed-" + std::to_string(pc), [this, pc] { cmd_speed(pc / 100.0); });
    add_action("delete", [this] { cmd_delete(false); });
    add_action("ripple-delete", [this] { cmd_delete(true); });
    add_action("select-none", [this] { editor_.select(0); });
    add_action("select-all", [this] { cmd_select_all(); });
    add_action("relink", [this] {
        const auto missing = editor_.project.missing_media();
        if (missing.empty())
            hint("No media is missing");
        else
            offer_relink(missing);
    });
    add_action("copy", [this] { cmd_copy(false); });
    add_action("cut", [this] { cmd_copy(true); });
    add_action("paste", [this] { cmd_paste(); });
    add_action("duplicate", [this] { cmd_duplicate(); });
    add_action("toggle-link", [this] { cmd_toggle_link(); });
    add_action("detach-audio", [this] { cmd_detach_audio(); });
    add_action("sync-sound", [this] { cmd_sync_sound(); });
    add_action("export-edl", [this] { cmd_export_edit(0); });
    add_action("export-fcpxml", [this] { cmd_export_edit(1); });
    add_action("export-otio", [this] { cmd_export_edit(2); });
    add_action("import-edl", [this] { cmd_import_edl(); });
    add_action("seq-new", [this] { cmd_new_sequence(false); });
    add_action("seq-duplicate", [this] { cmd_new_sequence(true); });
    add_action("seq-rename", [this] { cmd_rename_sequence(); });
    add_action("seq-delete", [this] { cmd_delete_sequence(); });
    add_action("seq-nest", [this] { cmd_nest_selected(); });
    add_action("source-insert", [this] { cmd_source_edit(false); });
    add_action("source-overwrite", [this] { cmd_source_edit(true); });
    add_action("match-frame", [this] { cmd_match_frame(); });
    add_action("replace-clip", [this] { cmd_replace_clip(); });
    add_action("crossfade", [this] { cmd_crossfade(true); });
    add_action("dip-black", [this] { cmd_transition(TransitionType::DipBlack); });
    add_action("dip-white", [this] { cmd_transition(TransitionType::DipWhite); });
    add_action("wipe", [this] { cmd_transition(TransitionType::Wipe); });
    add_action("slide", [this] { cmd_transition(TransitionType::Slide); });
    add_action("command-search", [this] { show_palette(); });
    add_action("focus-mode", [this] { set_focus_mode(!focus_mode_); });
    add_action("mode-simple", [this] { set_simple_mode(true); });
    add_action("mode-advanced", [this] { set_simple_mode(false); });
    add_action("prev-key", [this] { cmd_prev_key(); });
    add_action("next-key", [this] { cmd_next_key(); });
    add_action("add-key", [this] { cmd_add_key(); });
    add_action("delete-key", [this] { cmd_delete_key(); });
    add_action("close-gap", [this] { cmd_close_gap(gap_track_, gap_at_); });
    add_action("tour", [this] { show_tour(0); });
    add_action("sample", [this] { cmd_sample(); });
    add_action("no-crossfade", [this] { cmd_crossfade(false); });
    add_action("add-text", [this] { cmd_add_text("Lower third"); });
    add_action("add-adjustment", [this] { cmd_add_adjustment(); });
    add_action("copy-grade", [this] {
        inspector_->colour().copy_grade();
        update_actions();  // Paste Grade has something now
    });
    add_action("paste-grade", [this] { inspector_->colour().paste_grade(); });
    add_action("reset-grade", [this] { inspector_->colour().reset_grade(); });
    add_action("colour-tab", [this] {
        if (simple_mode_) {
            hint("Colour grading is in Advanced mode");
            return;
        }
        inspector_->show_colour_tab();
    });
    add_action("reset-placement", [this] {
        const int id = editor_.selected();
        editor_.edit("Reset placement", [id](Project &p) {
            Clip *c = p.clip(id);
            if (!c || !p.editable(id) || c->kind == ClipKind::Text)
                return false;
            c->fit = true;
            c->fill = false;
            c->xf = Transform();
            return true;
        });
    });
    add_action("normalize-clip", [this] {
        if (inspector_)
            inspector_->normalize_clip();
    });
    add_action("add-video-track", [this] { cmd_add_track(TrackKind::Video); });
    add_action("add-overlay-track", [this] { cmd_add_track(TrackKind::Overlay); });
    add_action("add-audio-track", [this] { cmd_add_track(TrackKind::Audio); });
    add_action("remove-empty-tracks", [this] { cmd_remove_empty_tracks(); });
    add_action("marker", [this] { cmd_marker(); });
    add_action("set-in", [this] { cmd_set_in(true); });
    add_action("set-out", [this] { cmd_set_in(false); });
    add_action("clear-in-out", [this] {
        editor_.edit("Clear In/Out", [](Project &p) {
            if (p.in_point < 0 && p.out_point < 0)
                return false;
            p.in_point = p.out_point = -1;
            return true;
        });
    });
    add_action("zoom-in", [this] { timeline_->set_zoom(timeline_->zoom() * 1.5); });
    add_action("zoom-out", [this] { timeline_->set_zoom(timeline_->zoom() / 1.5); });
    add_action("zoom-fit", [this] { timeline_->zoom_to_fit(); });
    add_action("quality-full", [this] { preview_->set_quality("full"); });
    add_action("quality-half", [this] { preview_->set_quality("half"); });
    add_action("quality-quarter", [this] { preview_->set_quality("quarter"); });
    add_action("fullscreen", [this] { cmd_fullscreen(); });
    add_action("scopes", [this] { cmd_scopes(); });
    actions_->add_action_bool("use-proxies", [this] {
        auto a = Glib::RefPtr<Gio::SimpleAction>::cast_dynamic(actions_->lookup_action("use-proxies"));
        bool v = false;
        a->get_state(v);
        a->set_state(Glib::Variant<bool>::create(!v));
        preview_->engine().set_use_proxies(!v);
        editor_.analyzer.set_proxies(!v);
        app_settings::set_int("use_proxies", !v ? 1 : 0);
        update_status();
    }, app_settings::get_int("use_proxies", 1) != 0);
    add_action("proxy-half", [this] { set_proxy_size(2); });
    add_action("proxy-quarter", [this] { set_proxy_size(4); });
    add_action("zebras", [this] {
        if (simple_mode_) {
            hint("Zebras are in Advanced mode");
            return;
        }
        preview_->set_exposure_overlay(preview_->exposure_overlay() == "zebra" ? "off" : "zebra");
    });
    add_action("false-colour", [this] {
        if (simple_mode_) {
            hint("False colour is in Advanced mode");
            return;
        }
        preview_->set_exposure_overlay(preview_->exposure_overlay() == "false" ? "off" : "false");
    });
    add_action("shortcuts", [this] { cmd_shortcuts(); });
    add_action("about", [this] { cmd_about(); });
    add_action("play", [this] { preview_->toggle_play(); });
    auto snap = actions_->add_action_bool("snapping", [this] {
        timeline_->snapping = !timeline_->snapping;
        auto a = Glib::RefPtr<Gio::SimpleAction>::cast_dynamic(actions_->lookup_action("snapping"));
        a->set_state(Glib::Variant<bool>::create(timeline_->snapping));
        if (snap_)
            snap_->set_active(timeline_->snapping);
    }, true);
    auto safe = actions_->add_action_bool("safe-area", [this] {
        auto a = Glib::RefPtr<Gio::SimpleAction>::cast_dynamic(actions_->lookup_action("safe-area"));
        bool v = false;
        a->get_state(v);
        a->set_state(Glib::Variant<bool>::create(!v));
        preview_->set_safe_area(!v);
    }, false);
    (void)snap;
    (void)safe;
    insert_action_group("win", actions_);
}

namespace {
Gtk::MenuItem *item(Gtk::Menu &menu, const std::string &label, const std::string &action, const std::string &accel = "") {
    auto *mi = Gtk::manage(new Gtk::MenuItem(label, true));
    gtk_actionable_set_action_name(GTK_ACTIONABLE(mi->gobj()), ("win." + action).c_str());
    if (!accel.empty()) {
        // Show single-key shortcuts (handled in on_key_press_event).
        auto *child = dynamic_cast<Gtk::AccelLabel *>(mi->get_child());
        guint key = 0;
        GdkModifierType mods = GdkModifierType(0);
        gtk_accelerator_parse(accel.c_str(), &key, &mods);
        if (child)
            child->set_accel(key, Gdk::ModifierType(mods));
    }
    menu.append(*mi);
    return mi;
}
Gtk::CheckMenuItem *check(Gtk::Menu &menu, const std::string &label, const std::string &action) {
    auto *mi = Gtk::manage(new Gtk::CheckMenuItem(label, true));
    gtk_actionable_set_action_name(GTK_ACTIONABLE(mi->gobj()), ("win." + action).c_str());
    menu.append(*mi);
    return mi;
}
void sep(Gtk::Menu &menu) { menu.append(*Gtk::manage(new Gtk::SeparatorMenuItem())); }
Gtk::Menu *top(Gtk::MenuBar &bar, const std::string &label) {
    auto *mi = Gtk::manage(new Gtk::MenuItem(label, true));
    auto *m = Gtk::manage(new Gtk::Menu());
    mi->set_submenu(*m);
    bar.append(*mi);
    return m;
}
}  // namespace

Gtk::Menu *MainWindow::effects_menu() {
    auto *m = Gtk::manage(new Gtk::Menu());
    bool audio_sep = false;
    for (const auto &info : effect_catalog()) {
        if (info.type == "volume")
            continue;  // the clip's own Volume does this now
        if (info.audio && !audio_sep) {
            sep(*m);
            audio_sep = true;
        }
        auto *mi = Gtk::manage(new Gtk::MenuItem(info.name + (info.audio ? " (audio)" : "")));
        const std::string type = info.type;
        mi->signal_activate().connect([this, type] { inspector_->add_effect(type); });
        m->append(*mi);
    }
    return m;
}

void MainWindow::build_menu() {
    auto *file = top(menubar_, "_File");
    item(*file, "_New Project", "new", "<Primary>n");
    item(*file, "Try a _Sample Project", "sample");
    item(*file, "_Open\u2026", "open", "<Primary>o");
    auto *recent = Gtk::manage(new Gtk::MenuItem("Open _Recent", true));
    recent->set_submenu(recent_menu_);
    file->append(*recent);
    file->signal_show().connect([this] { rebuild_recent(); });
    item(*file, "_Save", "save", "<Primary>s");
    item(*file, "Save _As\u2026", "save-as", "<Primary><Shift>s");
    sep(*file);
    item(*file, "_Import Media\u2026", "import", "<Primary>i");
    item(*file, "_Relink Missing Media\u2026", "relink");
    item(*file, "_Export\u2026", "export", "<Primary>e");
    item(*file, "Export _Again", "export-again", "<Primary><Shift>e");
    item(*file, "Export _Queue\u2026", "export-queue");
    // FW5: hand the edit to a colourist or sound mixer.
    auto *handoff = Gtk::manage(new Gtk::MenuItem("Export the _Edit As", true));
    handoff_item_ = handoff;
    auto *hsub = Gtk::manage(new Gtk::Menu());
    item(*hsub, "_EDL (CMX 3600, one per track)\u2026", "export-edl");
    item(*hsub, "_Final Cut Pro XML\u2026", "export-fcpxml");
    item(*hsub, "_OpenTimelineIO\u2026", "export-otio");
    handoff->set_submenu(*hsub);
    file->append(*handoff);
    import_edl_item_ = item(*file, "Import an E_DL\u2026", "import-edl");
    sep(*file);
    item(*file, "Project Se_ttings\u2026", "project-settings");
    sep(*file);
    item(*file, "_Quit", "quit", "<Primary>q");

    auto *edit = top(menubar_, "_Edit");
    item(*edit, "_Undo", "undo", "<Primary>z");
    item(*edit, "_Redo", "redo", "<Primary><Shift>z");
    sep(*edit);
    item(*edit, "_Split at Playhead", "split", "s");
    item(*edit, "_Delete", "delete", "Delete");
    item(*edit, "Ripple Dele_te", "ripple-delete", "<Shift>Delete");
    item(*edit, "_Close this Gap", "close-gap");
    sep(*edit);
    item(*edit, "Cu_t", "cut", "<Primary>x");
    item(*edit, "_Copy", "copy", "<Primary>c");
    item(*edit, "_Paste at Playhead", "paste", "<Primary>v");
    item(*edit, "D_uplicate", "duplicate", "<Primary>d");
    sep(*edit);
    item(*edit, "Select _All", "select-all", "<Primary>a");
    item(*edit, "Select _None", "select-none", "Escape");

    auto *clip = top(menubar_, "_Clip");
    {
        auto *sp = Gtk::manage(new Gtk::MenuItem("Spee_d", true));
        speed_menu_ = sp;
        auto *sm = Gtk::manage(new Gtk::Menu());
        sp->set_submenu(*sm);
        item(*sm, "25 % (Slow motion)", "speed-25");
        item(*sm, "50 %", "speed-50");
        item(*sm, "75 %", "speed-75");
        item(*sm, "_Normal (100 %)", "speed-100");
        item(*sm, "150 %", "speed-150");
        item(*sm, "200 % (Fast)", "speed-200");
        item(*sm, "400 %", "speed-400");
        clip->append(*sp);
    }
    item(*clip, "_Freeze Frame", "freeze", "f");
    sep(*clip);
    item(*clip, "_Link / Unlink Audio", "toggle-link", "<Primary>l");
    item(*clip, "_Detach Audio", "detach-audio");
    sync_item_ = item(*clip, "S_ync Sound from a Recorder\u2026", "sync-sound");
    sep(*clip);
    item(*clip, "_Insert from Source", "source-insert", "comma");
    item(*clip, "_Overwrite from Source", "source-overwrite", "period");
    item(*clip, "_Match Frame", "match-frame", "<Shift>f");
    item(*clip, "Re_place with Source Clip", "replace-clip");
    sep(*clip);
    auto *trans = Gtk::manage(new Gtk::MenuItem("_Transition In", true));
    transition_menu_ = trans;
    auto *tm = Gtk::manage(new Gtk::Menu());
    trans->set_submenu(*tm);
    item(*tm, "_Crossfade", "crossfade");
    item(*tm, "Dip to _Black", "dip-black");
    item(*tm, "Dip to _White", "dip-white");
    item(*tm, "_Wipe", "wipe");
    item(*tm, "_Slide", "slide");
    clip->append(*trans);
    item(*clip, "_Remove Transition", "no-crossfade");
    sep(*clip);
    item(*clip, "Add _Text", "add-text", "t");
    item(*clip, "Track _Motion\u2026", "track-motion");
    item(*clip, "Reset _Placement", "reset-placement");
    item(*clip, "_Normalize Clip Audio", "normalize-clip");
    item(*clip, "Add _Keyframe at Playhead", "add-key");
    item(*clip, "_Previous Keyframe", "prev-key", "bracketleft");
    item(*clip, "_Next Keyframe", "next-key", "bracketright");
    item(*clip, "Delete Key_frame", "delete-key");
    adjust_item_ = item(*clip, "Add Ad_justment Layer", "add-adjustment");
    sep(*clip);
    colour_item_ = item(*clip, "Colou_r…", "colour-tab");
    copy_grade_item_ = item(*clip, "Cop_y Grade", "copy-grade", "<Primary><Alt>c");
    paste_grade_item_ = item(*clip, "Paste _Grade", "paste-grade", "<Primary><Alt>v");
    reset_grade_item_ = item(*clip, "Reset Gr_ade", "reset-grade");

    auto *caps = top(menubar_, "C_aptions");
    item(*caps, "_Import Captions (SRT or VTT)\u2026", "captions-import");
    item(*caps, "_Add Caption at Playhead", "caption-add", "<Shift>c");
    item(*caps, "Caption _Style\u2026", "caption-style");
    item(*caps, "Show / _Hide Captions", "captions-toggle");
    sep(*caps);
    item(*caps, "_Export Captions (SRT or VTT)\u2026", "captions-export");

    auto *track = top(menubar_, "_Track");
    item(*track, "Record _Voice-Over\u2026", "voice-over", "<Primary>r");
    sep(*track);
    item(*track, "Add _Video Track", "add-video-track");
    item(*track, "Add _Overlay Track", "add-overlay-track");
    item(*track, "Add _Audio Track", "add-audio-track");
    sep(*track);
    item(*track, "_Remove Empty Tracks", "remove-empty-tracks");
    sep(*track);
    item(*track, "Add _Marker", "marker", "m");
    item(*track, "Set _In Point", "set-in", "i");
    item(*track, "Set O_ut Point", "set-out", "o");
    item(*track, "_Clear In/Out", "clear-in-out");

    auto *fx = Gtk::manage(new Gtk::MenuItem("Effe_cts", true));
    fx->set_submenu(*effects_menu());
    menubar_.append(*fx);

    // FW8: sequences.
    auto *seqm = top(menubar_, "_Sequence");
    seq_top_ = dynamic_cast<Gtk::MenuItem *>(menubar_.get_children().back());
    item(*seqm, "_New Sequence", "seq-new");
    item(*seqm, "_Duplicate Sequence", "seq-duplicate");
    item(*seqm, "_Rename Sequence\u2026", "seq-rename");
    item(*seqm, "De_lete Sequence", "seq-delete");
    sep(*seqm);
    item(*seqm, "_Nest Selected Clips", "seq-nest");
    {
        auto *ins = Gtk::manage(new Gtk::MenuItem("_Insert a Sequence at the Playhead", true));
        nest_menu_ = Gtk::manage(new Gtk::Menu());
        ins->set_submenu(*nest_menu_);
        seqm->append(*ins);
        seqm->signal_show().connect([this] { rebuild_nest_menu(); });
    }

    auto *view = top(menubar_, "_View");
    item(*view, "Preview _Full Quality", "quality-full");
    item(*view, "Preview _Half Quality", "quality-half");
    item(*view, "Preview _Quarter Quality", "quality-quarter");
    sep(*view);
    item(*view, "Zoom _In", "zoom-in", "equal");
    item(*view, "Zoom _Out", "zoom-out", "minus");
    item(*view, "Zoom to _Fit", "zoom-fit", "backslash");
    sep(*view);
    check(*view, "_Snapping", "snapping");
    check(*view, "Safe _Area Guide", "safe-area");
    sep(*view);
    scopes_item_ = item(*view, "S_copes and Loudness…", "scopes", "<Primary><Shift>u");
    zebras_item_ = item(*view, "_Zebras (95 IRE)", "zebras");
    false_item_ = item(*view, "False _Colour", "false-colour");
    sep(*view);
    {
        Gtk::RadioMenuItem::Group g;
        mode_simple_item_ = Gtk::manage(new Gtk::RadioMenuItem(g, "_Simple Mode", true));
        mode_advanced_item_ = Gtk::manage(new Gtk::RadioMenuItem(g, "_Advanced Mode", true));
        gtk_actionable_set_action_name(GTK_ACTIONABLE(mode_simple_item_->gobj()), "win.mode-simple");
        gtk_actionable_set_action_name(GTK_ACTIONABLE(mode_advanced_item_->gobj()), "win.mode-advanced");
        view->append(*mode_simple_item_);
        view->append(*mode_advanced_item_);
    }
    sep(*view);
    item(*view, "_Focus Mode (preview and timeline)", "focus-mode", "<Primary><Shift>f");
    item(*view, "Full_screen Preview", "fullscreen", "F11");

    auto *help = top(menubar_, "_Help");
    item(*help, "_Search Commands…", "command-search", "<Primary>k");
    item(*help, "_Keyboard Shortcuts", "shortcuts", "question");
    item(*help, "Quick _Tour", "tour");
    item(*help, "_About", "about", "F1");
}

void MainWindow::set_proxy_size(int divisor) {
    editor_.analyzer.set_proxy_divisor(divisor);
    app_settings::set_int("proxy_divisor", divisor);
    hint(divisor == 4 ? "Proxies: a quarter of the source width. Missing ones are being made."
                      : "Proxies: half the source width. Missing ones are being made.");
    update_status();
}

void MainWindow::cmd_scopes() {
    if (simple_mode_) {
        hint("Scopes are in Advanced mode");
        return;
    }
    if (!scopes_) {
        scopes_ = std::make_unique<ScopesWindow>(*this);
        scopes_->loudness_source = [this] { return preview_->engine().loudness(); };
        scopes_->on_reset_loudness = [this] { preview_->engine().reset_loudness(); };
        scopes_->signal_overlay.connect(
            [this](const std::string &mode, double ire) { preview_->set_exposure_overlay(mode, ire); });
        scopes_->signal_hide().connect([this] { preview_->on_picture = nullptr; });
        scopes_->signal_show().connect([this] {
            preview_->on_picture = [this](const AVFrame *f) {
                if (scopes_ && scopes_->get_visible())
                    scopes_->show_picture(f);
            };
            preview_->engine().refresh();
        });
    }
    preview_->on_picture = [this](const AVFrame *f) {
        if (scopes_ && scopes_->get_visible())
            scopes_->show_picture(f);
    };
    scopes_->present();
    preview_->engine().refresh();  // a picture for the scopes straight away
}

void MainWindow::build_toolbar() {
    toolbar_.get_style_context()->add_class("lve-toolbar");
    toolbar_.set_spacing(2);
    auto add = [this](const std::string &g, const std::string &tip, const std::string &action,
                      const std::string &label = "") {
        auto *b = glyph::button(g, tip, label);
        gtk_actionable_set_action_name(GTK_ACTIONABLE(b->gobj()), ("win." + action).c_str());
        toolbar_.pack_start(*b, Gtk::PACK_SHRINK);
        return b;
    };
    auto gap = [this] {
        auto *s = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        s->set_margin_top(4);
        s->set_margin_bottom(4);
        toolbar_.pack_start(*s, Gtk::PACK_SHRINK, 6);
    };
    add("new", "New project (Ctrl+N)", "new");
    add("open", "Open a project (Ctrl+O)", "open");
    add("save", "Save (Ctrl+S)", "save");
    gap();
    add("undo", "Undo (Ctrl+Z)", "undo");
    add("redo", "Redo (Shift+Ctrl+Z)", "redo");
    gap();
    add("import", "Import video, music and pictures (Ctrl+I)", "import", "Import");
    add("title", "Add a title at the playhead (T)", "add-text", "Title");

    // Centre: project name and the save state.
    project_label_.get_style_context()->add_class("lve-project-name");
    project_label_.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    project_label_.set_max_width_chars(18);
    project_label_.set_width_chars(8);
    saved_chip_.get_style_context()->add_class("chip");
    saved_chip_.set_valign(Gtk::ALIGN_CENTER);
    saved_chip_.set_ellipsize(Pango::ELLIPSIZE_NONE);
    saved_chip_.set_single_line_mode(true);
    saved_chip_.set_width_chars(16);
    title_box_.pack_start(project_label_, Gtk::PACK_SHRINK);
    title_box_.pack_start(saved_chip_, Gtk::PACK_SHRINK);
    toolbar_.set_center_widget(title_box_);

    auto *exp = glyph::button("export", "Export the video (Ctrl+E)", "Export", "accent");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(exp->gobj()), "win.export");
    if (auto *icon = dynamic_cast<glyph::Icon *>(static_cast<Gtk::Box *>(exp->get_child())->get_children()[0]))
        icon->set_color(1, 1, 1);
    export_btn_ = exp;
    // Keep Export outside the scrolling toolbar so it stays reachable at 800 px.
    toolbar_row_.pack_end(*exp, Gtk::PACK_SHRINK, 4);
    auto *help = glyph::button("help", "Keyboard shortcuts (?)", "");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(help->gobj()), "win.shortcuts");
    toolbar_.pack_end(*help, Gtk::PACK_SHRINK, 4);
    auto *search = glyph::button("search", "Search every command (Ctrl+K)", "Search  Ctrl+K");
    search_btn_ = search;
    gtk_actionable_set_action_name(GTK_ACTIONABLE(search->gobj()), "win.command-search");
    search->get_style_context()->add_class("dim");
    toolbar_.pack_end(*search, Gtk::PACK_SHRINK);
    mode_switch_.add_item("simple", "Simple", "Simple: cut, trim, titles, music, transitions, effects, export");
    mode_switch_.add_item("advanced", "Advanced", "Advanced: colour, sequences, scopes and interchange");
    mode_switch_.set_tooltip_text("Simple or Advanced interface. The project is unchanged.");
    mode_switch_.signal_changed.connect([this](const std::string &id) { set_simple_mode(id == "simple"); });
    toolbar_.pack_end(mode_switch_, Gtk::PACK_SHRINK, 6);
}

void MainWindow::build_timeline_bar() {
    timeline_bar_.get_style_context()->add_class("lve-timeline-bar");
    timeline_bar_.set_spacing(2);
    // Tools: one is on, shown as a lit toggle.
    tool_select_ = glyph::toggle("select", "Select and move (V)", "Select");
    tool_razor_ = glyph::toggle("razor", "Razor: click a clip to split it (C)", "Razor");
    tool_trim_ = glyph::toggle("trim", "Trim (R): drag a cut to roll it, a clip to slip it, Shift-drag to slide it. "
                                       "+ or \u2212 then a number of frames trims exactly.", "Trim");
    tool_select_->set_active(true);
    for (auto pr : {std::pair<Gtk::ToggleButton *, TimelineView::Tool>{tool_select_, TimelineView::Tool::Select},
                    {tool_razor_, TimelineView::Tool::Razor}, {tool_trim_, TimelineView::Tool::Trim}}) {
        Gtk::ToggleButton *b = pr.first;
        const TimelineView::Tool t = pr.second;
        b->signal_toggled().connect([this, b, t] {
            if (b->get_active()) {
                set_tool(t);
            } else if (!tool_select_->get_active() && !tool_razor_->get_active() && !tool_trim_->get_active()) {
                b->set_active(true);  // one is always on
            }
        });
    }
    // FW8: which sequence the timeline shows.
    seq_combo_.set_tooltip_text("The sequence on the timeline (Sequence menu: new, duplicate, nest)");
    seq_combo_.signal_changed().connect([this] {
        if (seq_updating_)
            return;
        const int id = std::atoi(seq_combo_.get_active_id().c_str());
        if (id && id != editor_.project.sequence_id)
            open_sequence_ui(id);
    });
    timeline_bar_.pack_start(seq_combo_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*tool_select_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*tool_razor_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*tool_trim_, Gtk::PACK_SHRINK);
    // FW7 numeric trim: "+5" / "-12" frames.
    {
        auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6));
        box->set_border_width(10);
        trim_what_.set_xalign(0);
        trim_what_.get_style_context()->add_class("dim-label");
        box->pack_start(trim_what_, Gtk::PACK_SHRINK);
        trim_entry_.set_width_chars(8);
        trim_entry_.set_placeholder_text("+5 or \u22123");
        box->pack_start(trim_entry_, Gtk::PACK_SHRINK);
        box->pack_start(*dim_text("Frames. Enter trims, Esc cancels."), Gtk::PACK_SHRINK);
        box->show_all();
        trim_pop_.add(*box);
        trim_pop_.set_relative_to(*tool_trim_);
        trim_entry_.signal_activate().connect([this] {
            const std::string t = trim_entry_.get_text();
            const char *c = t.c_str();
            while (*c == ' ')
                ++c;
            int sign = 1;
            if (*c == '+' || *c == '-') {
                sign = *c == '-' ? -1 : 1;
                ++c;
            } else if (std::strncmp(c, "\u2212", 3) == 0) {
                sign = -1;
                c += 3;
            }
            const int n = std::atoi(c);
            trim_pop_.popdown();
            std::string what;
            timeline_->trim_by_frames(sign * n, &what);
            hint(what);
        });
    }
    auto sep = [this] {
        auto *s = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));
        s->set_margin_top(3);
        s->set_margin_bottom(3);
        timeline_bar_.pack_start(*s, Gtk::PACK_SHRINK, 6);
    };
    sep();
    auto addb = [this](const std::string &g, const std::string &tip, const std::string &action,
                       const std::string &label = "") {
        auto *b = glyph::button(g, tip, label);
        gtk_actionable_set_action_name(GTK_ACTIONABLE(b->gobj()), ("win." + action).c_str());
        timeline_bar_.pack_start(*b, Gtk::PACK_SHRINK);
    };
    addb("split", "Split at the playhead (S)", "split");
    addb("trash", "Delete (Del). Shift+Del closes the gap", "delete");
    addb("marker", "Add a marker (M)", "marker");
    sep();
    snap_ = glyph::toggle("magnet", "Snap edges to clips, markers and the playhead (N)", "Snap");
    snap_->set_active(true);
    snap_->signal_toggled().connect([this] {
        timeline_->snapping = snap_->get_active();
        auto a = Glib::RefPtr<Gio::SimpleAction>::cast_dynamic(actions_->lookup_action("snapping"));
        if (a)
            a->set_state(Glib::Variant<bool>::create(timeline_->snapping));
    });
    ripple_ = glyph::toggle("ripple", "Ripple: trims and deletes move later clips so no gap is left", "Ripple");
    ripple_->signal_toggled().connect([this] {
        timeline_->ripple = ripple_->get_active();
        if (timeline_->ripple)
            ripple_->get_style_context()->add_class("ripple-on");
        else
            ripple_->get_style_context()->remove_class("ripple-on");
        hint(timeline_->ripple ? "Ripple on: trims and deletes shift later clips"
                               : "Ripple off: gaps stay");
        timeline_->refresh();
    });
    link_ = glyph::toggle("link", "Move and trim a clip's sound with its picture (hold Alt to move one)",
                          "Keep audio with video");
    link_->set_active(true);
    link_->signal_toggled().connect([this] { timeline_->linked = link_->get_active(); });
    timeline_bar_.pack_start(*snap_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*ripple_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*link_, Gtk::PACK_SHRINK);

    auto *fit = glyph::button("fit", "Zoom to fit (\\)", "Fit");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(fit->gobj()), "win.zoom-fit");
    timeline_bar_.pack_end(*fit, Gtk::PACK_SHRINK);
    auto *zin = glyph::button("zoomin", "Zoom in (=)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(zin->gobj()), "win.zoom-in");
    timeline_bar_.pack_end(*zin, Gtk::PACK_SHRINK);
    zoom_.set_range(std::log2(1.0), std::log2(600.0));
    zoom_.set_draw_value(false);
    zoom_.set_size_request(130, -1);
    zoom_.get_style_context()->add_class("slim");
    zoom_.set_value(std::log2(timeline_->zoom()));
    zoom_.signal_value_changed().connect([this] {
        if (!syncing_zoom_)
            timeline_->set_zoom(std::pow(2.0, zoom_.get_value()), -1, false);
    });
    timeline_bar_.pack_end(zoom_, Gtk::PACK_SHRINK);
    auto *zout = glyph::button("zoomout", "Zoom out (-)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(zout->gobj()), "win.zoom-out");
    timeline_bar_.pack_end(*zout, Gtk::PACK_SHRINK);
}

// ---------------------------------------------------------------- state

void MainWindow::update_title() {
    const std::string name = editor_.display_name();
    set_title((editor_.dirty() ? "\u2022 " : "") + name + " \u2014 Lunduke Video Editor");
    project_label_.set_text(name);
    auto sc = saved_chip_.get_style_context();
    const bool empty = editor_.project.duration() == 0 && editor_.project.media.empty();
    if (editor_.dirty() && !empty) {
        saved_chip_.set_text("Unsaved changes");
        sc->remove_class("chip-ok");
        sc->add_class("chip-busy");
    } else {
        saved_chip_.set_text(editor_.path().empty() ? "New project" : "\u2713 Saved");
        sc->remove_class("chip-busy");
        if (editor_.path().empty())
            sc->remove_class("chip-ok");
        else
            sc->add_class("chip-ok");
    }
}

void MainWindow::update_actions() {
    const Project &p = editor_.project;
    const int id = editor_.selected();
    const Clip *c = p.clip(id);
    const bool editable = c && p.editable(id);
    enable("undo", editor_.history.can_undo());
    enable("redo", editor_.history.can_redo());
    const bool any = !editor_.selection().empty();
    enable("delete", editable || editor_.selection().size() > 1);
    enable("ripple-delete", editable || editor_.selection().size() > 1);
    enable("prev-key", c && !c->keys.empty());
    enable("next-key", c && !c->keys.empty());
    enable("add-key", editable || p.duration() > 0);
    enable("delete-key", timeline_ && timeline_->has_key_selection());
    enable("close-gap", gap_track_ != 0);
    enable("copy", any);
    enable("cut", any);
    enable("duplicate", any);
    enable("paste", !editor_.clipboard.empty());
    enable("split", p.duration() > 0);
    const bool has_captions = caption_track(p) != 0;
    enable("captions-export", has_captions && !caption_cues(p).empty());
    enable("caption-style", has_captions);
    enable("captions-toggle", has_captions);
    const bool timed = editable && c->kind == ClipKind::Media;
    enable("freeze", p.duration() > 0);  // uses the clip under the playhead
    for (int pc : {25, 50, 75, 100, 150, 200, 400})
        enable("speed-" + std::to_string(pc), timed && c->hold == 0);
    enable("toggle-link", editable && (c->link || (c->pair && p.clip(c->pair))));
    enable("detach-audio", editable && c->link && p.track_of(id)->kind != TrackKind::Audio);
    enable("seq-delete", !simple_mode_ && !p.sequences.empty());
    enable("seq-nest", !simple_mode_ && any);
    enable("seq-new", !simple_mode_);
    enable("seq-duplicate", !simple_mode_);
    enable("seq-rename", !simple_mode_);
    refresh_sequences();
    const bool src = source_ && source_->loaded();
    if (src)
        source_->set_tracks(p);
    enable("source-insert", src);
    enable("source-overwrite", src);
    enable("match-frame", p.duration() > 0);
    enable("replace-clip", src && editable && (c->kind == ClipKind::Media || c->kind == ClipKind::Image));
    enable("sync-sound", !simple_mode_ && editable && c->kind == ClipKind::Media && p.track_of(id)->picture());
    const bool can_trans = editable && p.previous_adjacent(id);
    for (const char *a : {"crossfade", "dip-black", "dip-white", "wipe", "slide"})
        enable(a, can_trans);
    // U4: the submenus and the colour items follow the selection too.
    if (transition_menu_)
        transition_menu_->set_sensitive(can_trans);
    if (speed_menu_)
        speed_menu_->set_sensitive(timed && c->hold == 0);
    const Track *ctr = c ? p.track_of(id) : nullptr;
    const bool gradeable = c && c->kind != ClipKind::Text && ctr && ctr->picture();
    const bool many = editor_.selection().size() > 1;
    enable("colour-tab", gradeable && !simple_mode_);
    enable("copy-grade", gradeable && !simple_mode_);
    enable("paste-grade", !simple_mode_ && ColourPanel::has_copied_grade() && ((gradeable && editable) || many));
    enable("reset-grade", !simple_mode_ && ((gradeable && editable) || many));
    enable("add-adjustment", !simple_mode_);
    enable("scopes", !simple_mode_);
    enable("zebras", !simple_mode_);
    enable("false-colour", !simple_mode_);
    enable("import-edl", !simple_mode_);
    enable("no-crossfade", editable && c->transition > 0);
    enable("reset-placement", editable && c->kind != ClipKind::Text && p.track_of(id)->picture());
    enable("normalize-clip", editable && c && p.track_of(id) && p.track_of(id)->kind == TrackKind::Audio);
    enable("export", p.duration() > 0);
    for (const char *a : {"export-edl", "export-fcpxml", "export-otio"})
        enable(a, !simple_mode_ && !edl_tracks(p).empty());
    enable("add-video-track", p.count_tracks(TrackKind::Video) < Project::kMaxVideoTracks);
    enable("add-overlay-track", p.count_tracks(TrackKind::Overlay) < Project::kMaxOverlayTracks);
    enable("add-audio-track", p.count_tracks(TrackKind::Audio) < Project::kMaxAudioTracks);
    update_title();
}

void MainWindow::hint(const std::string &text) { status_left_.set_text(text); }

void MainWindow::prioritize_analysis() {
    std::set<std::string> used;
    for (const auto &t : editor_.project.tracks)
        for (const auto &c : t.clips)
            if (c.kind == ClipKind::Media && !c.path.empty())
                used.insert(c.path);
    std::set<std::string> vis = timeline_ ? timeline_->visible_media() : used;
    if (used == prioritized_ && vis == visible_media_)
        return;
    prioritized_ = used;
    visible_media_ = vis;
    editor_.analyzer.prioritize(vis, used);
}

void MainWindow::update_status() {
    // PF1: proxy making waits while the preview plays.
    editor_.analyzer.set_paused(preview_->engine().playing() || preview_->engine().scrubbing());
    const AnalyzerStatus a = editor_.analyzer.status();
    std::string right;
    if (a.stabilize) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "Stabilizing %s (%.0f%%)",
                      a.stabilize_current.empty() ? "clip" : a.stabilize_current.c_str(), a.stabilize_progress * 100);
        right = buf;
    } else if (a.queued > 0) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "Preparing %s (%.0f%%)%s", a.current.c_str(), a.progress * 100,
                      a.queued > 1 ? (" + " + std::to_string(a.queued - 1) + " more").c_str() : "");
        right = buf;
    } else if (a.proxies_wanted > 0) {
        right = a.proxies_ready >= a.proxies_wanted
                    ? std::string("\u2713 Smooth preview ready")
                    : "Making smooth preview " + std::to_string(a.proxies_ready) + "/" + std::to_string(a.proxies_wanted);
    }
    const std::string q = preview_->quality();
    right += (right.empty() ? "" : "   \u00b7   ") + std::string("Preview ") +
             (q == "full" ? "Full" : q == "quarter" ? "Quarter" : "Half") +
             (preview_->engine().use_proxies() && a.proxies_wanted > 0 ? " (proxies)" : "");
    if (!preview_->engine().sound_ok())
        right += "   \u00b7   no sound device";
    if (!editor_.autosave_time().empty())
        right += "   \u00b7   Autosaved " + editor_.autosave_time();
    status_right_.set_text(right);
}

void MainWindow::rebuild_recent() {
    for (auto *w : recent_menu_.get_children())
        recent_menu_.remove(*w);
    auto list = editor_.recent();
    for (const auto &path : list) {
        auto *mi = Gtk::manage(new Gtk::MenuItem(Glib::path_get_basename(path)));
        mi->set_tooltip_text(path);
        mi->signal_activate().connect([this, path] {
            if (confirm_discard())
                open_project(path);
        });
        recent_menu_.append(*mi);
    }
    if (list.empty()) {
        auto *mi = Gtk::manage(new Gtk::MenuItem("No recent projects"));
        mi->set_sensitive(false);
        recent_menu_.append(*mi);
    }
    recent_menu_.show_all();
}

// ---------------------------------------------------------------- files

// Quitting: an export still running is asked about first (review-1 B1),
// then unsaved changes.
bool MainWindow::confirm_quit() {
    if (export_ && export_->running()) {
        Gtk::MessageDialog d(*this, "An export is still running", false, Gtk::MESSAGE_WARNING, Gtk::BUTTONS_NONE,
                             true);
        d.set_secondary_text("Quitting now cancels it, and the unfinished file is deleted.");
        d.add_button("Quit When _Finished", 1);
        d.add_button("_Cancel Export and Quit", 2)->get_style_context()->add_class("destructive-action");
        d.add_button("_Keep Exporting", Gtk::RESPONSE_CANCEL)->get_style_context()->add_class("suggested-action");
        d.set_default_response(Gtk::RESPONSE_CANCEL);
        const int r = d.run();
        d.hide();
        if (r == 1) {
            quit_when_exported_ = true;
            toast("Lunduke Video Editor will quit when the export finishes");
            return false;
        }
        if (r != 2)
            return false;
    }
    return confirm_discard();
}

bool MainWindow::confirm_discard() {
    if (!editor_.dirty() || (editor_.project.duration() == 0 && editor_.project.media.empty() && editor_.path().empty()))
        return true;
    Gtk::MessageDialog d(*this, "Save changes to \u201c" + editor_.display_name() + "\u201d?", false,
                         Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
    d.set_secondary_text("Your changes will be lost if you don't save them.");
    d.add_button("Do_n't Save", Gtk::RESPONSE_NO);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Save", Gtk::RESPONSE_YES)->get_style_context()->add_class("suggested-action");
    d.set_default_response(Gtk::RESPONSE_YES);
    const int r = d.run();
    d.hide();
    if (r == Gtk::RESPONSE_YES)
        return cmd_save();
    return r == Gtk::RESPONSE_NO;
}

bool MainWindow::open_project(const std::string &path) {
    std::string error;
    std::vector<std::string> missing;
    preview_->pause();
    if (!editor_.load(path, &error, &missing)) {
        const std::string title = "Could not open \u201c" + Glib::path_get_basename(path) + "\u201d";
        // XML parser errors ("Error on line 13 char 70: ...") mean a damaged
        // or cut-off file: say that, with the parser's words as details (U3).
        std::string body = error;
        if (error.rfind("Error on line", 0) == 0 || error.find("Document ended unexpectedly") != std::string::npos ||
            error.find("damaged") != std::string::npos)
            body = "This project file is damaged or incomplete, so it can't be opened. An autosave or a backup copy "
                   "may still have your work.\n\nDetails: " +
                   error;
        if (get_mapped()) {
            message(*this, title, body);
        } else {
            // Opened from the command line: show the window first, so the
            // message has something behind it.
            auto conn = std::make_shared<sigc::connection>();
            *conn = signal_map().connect([this, conn, title, body] {
                conn->disconnect();
                auto alive = alive_;
                Glib::signal_timeout().connect_once(
                    [this, alive, title, body] {
                        if (alive && *alive)
                            message(*this, title, body);
                    },
                    300);
            });
        }
        return false;
    }
    if (!missing.empty()) {
        if (get_mapped()) {
            offer_relink(missing);
        } else {
            // Opened from the command line: let the window appear first, so
            // the question has something behind it.
            auto conn = std::make_shared<sigc::connection>();
            *conn = signal_map().connect([this, conn] {
                conn->disconnect();
                auto alive = alive_;
                Glib::signal_timeout().connect_once(
                    [this, alive] {
                        if (!alive || !*alive)
                            return;
                        const auto still = editor_.project.missing_media();
                        if (!still.empty())
                            offer_relink(still);
                    },
                    400);
            });
        }
    }
    timeline_->zoom_to_fit();
    preview_->seek(0);
    hint("Opened " + path);
    if (editor_.other_instance_has_project()) {
        message(*this, "This project is already open",
                "Another Lunduke Video Editor window has this project open. You can look and edit here, but Save will "
                "refuse to overwrite if that window saves first. Use Save As to keep both copies.");
    }
    return true;
}

void MainWindow::cmd_new() {
    if (!confirm_discard())
        return;
    preview_->pause();
    editor_.reset();
    preview_->seek(0);
    hint("New project");
}

// Where Open and Import start: the project's folder, else Videos, else home
// (GTK's default, Recent, is often empty on a fresh install).
static std::string start_folder(const std::string &project_path) {
    if (!project_path.empty()) {
        const std::string dir = Glib::path_get_dirname(project_path);
        if (Glib::file_test(dir, Glib::FILE_TEST_IS_DIR))
            return dir;
    }
    const char *v = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
    return v && Glib::file_test(v, Glib::FILE_TEST_IS_DIR) ? v : Glib::get_home_dir();
}

void MainWindow::cmd_open() {
    if (!confirm_discard())
        return;
    Gtk::FileChooserDialog d(*this, "Open Project", Gtk::FILE_CHOOSER_ACTION_OPEN);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Open", Gtk::RESPONSE_ACCEPT);
    auto f = Gtk::FileFilter::create();
    f->set_name("Lunduke Video Editor projects");
    f->add_pattern("*.lve");
    d.add_filter(f);
    d.set_current_folder(start_folder(editor_.path()));
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    const std::string path = d.get_filename();
    d.hide();
    open_project(path);
}

bool MainWindow::cmd_save() {
    if (editor_.path().empty())
        return cmd_save_as();
    std::string error;
    if (!editor_.save(editor_.path(), &error)) {
        message(*this, "Could not save the project", error);
        return false;
    }
    hint("Saved " + editor_.path());
    return true;
}

bool MainWindow::cmd_save_as() {
    Gtk::FileChooserDialog d(*this, "Save Project", Gtk::FILE_CHOOSER_ACTION_SAVE);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Save", Gtk::RESPONSE_ACCEPT);
    d.set_do_overwrite_confirmation(true);
    auto f = Gtk::FileFilter::create();
    f->set_name("Lunduke Video Editor projects");
    f->add_pattern("*.lve");
    d.add_filter(f);
    if (editor_.path().empty()) {
        const char *v = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
        d.set_current_folder(v && Glib::file_test(v, Glib::FILE_TEST_IS_DIR) ? v : Glib::get_home_dir());
        d.set_current_name("Untitled.lve");
    } else {
        d.set_filename(editor_.path());
    }
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return false;
    std::string path = d.get_filename();
    d.hide();
    if (path.size() < 4 || path.substr(path.size() - 4) != ".lve")
        path += ".lve";
    std::string error;
    if (!editor_.save(path, &error)) {
        message(*this, "Could not save the project", error);
        return false;
    }
    hint("Saved " + path);
    return true;
}

void MainWindow::cmd_import() {
    Gtk::FileChooserDialog d(*this, "Import Media", Gtk::FILE_CHOOSER_ACTION_OPEN);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Import", Gtk::RESPONSE_ACCEPT);
    d.set_select_multiple(true);
    auto media = Gtk::FileFilter::create();
    media->set_name("Video, audio and images");
    for (const char *m : {"video/*", "audio/*", "image/*"})
        media->add_mime_type(m);
    d.add_filter(media);
    auto all = Gtk::FileFilter::create();
    all->set_name("All files");
    all->add_pattern("*");
    d.add_filter(all);
    d.set_current_folder(start_folder(editor_.path()));
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    std::vector<std::string> files = d.get_filenames();
    d.hide();
    import_files(files, 0, 0, false);
}

void MainWindow::import_files(const std::vector<std::string> &files, Micros at, int track, bool place) {
    if (files.empty())
        return;
    auto failed = std::make_shared<std::vector<std::string>>();
    auto n = std::make_shared<int>(0);
    auto left = std::make_shared<int>(int(files.size()));
    auto t = std::make_shared<Micros>(at);
    hint(files.size() == 1 ? "Reading media…" : "Reading " + std::to_string(files.size()) + " files…");
    editor_.import_async_many(files, [this, failed, n, left, t, track, place](const std::string &f, bool ok,
                                                                            const std::string &error) {
            if (!ok) {
                failed->push_back(import_problem(Glib::path_get_basename(f), error));
            } else {
                ++*n;
                if (place) {
                    const int id = editor_.place(f, *t, track);
                    if (const Clip *c = editor_.project.clip(id)) {
                        *t = c->end();
                        editor_.select(id);
                    }
                }
            }
            if (--*left == 0) {
                if (*n)
                    hint("Imported " + count_of(std::size_t(*n), "file", "files") + (place ? " onto the timeline" : ""));
                else if (!failed->empty())
                    hint(failed->size() == 1 ? "Could not import that file" : "Could not import those files");
                else
                    hint("");
                if (!failed->empty()) {
                    std::string list;
                    for (const auto &x : *failed)
                        list += x + "\n";
                    message(*this, failed->size() == 1 ? "A file could not be imported" : "Some files could not be imported",
                            list, Gtk::MESSAGE_WARNING);
                }
            }
        });
}

void MainWindow::place_from_bin(const std::string &id) {
    if (id.rfind("title:", 0) == 0) {
        cmd_add_text(id.substr(6));
        return;
    }
    if (id.rfind("transition:", 0) == 0) {
        TransitionType type = TransitionType::Crossfade;
        transition_from_key(id.substr(11), type);
        cmd_transition(type);
        return;
    }
    const int clip = editor_.place(id, editor_.playhead(), 0);
    if (clip)
        editor_.select(clip);
    else
        hint("No free space at the playhead for that clip");
}

void MainWindow::cmd_export() {
    if (export_) {
        export_->present();
        return;
    }
    if (editor_.project.duration() <= 0) {
        hint("Nothing to export: the timeline is empty");
        return;
    }
    preview_->pause();
    export_ = std::make_unique<ExportDialog>(*this, editor_);
    // The editor stays usable while it renders: progress also shows in the
    // status bar, and closing the dialog keeps the export going.
    export_->signal_progress.connect([this](double f) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "Exporting %.0f%%  \u2197", f * 100);
        export_chip_.set_label(buf);
        export_chip_.show();
    });
    export_->signal_finished.connect([this](bool ok, std::string path) {
        export_chip_.hide();
        if (quit_when_exported_) {
            quit_when_exported_ = false;
            if (ok) {
                auto alive = alive_;
                Glib::signal_idle().connect_once([this, alive] {
                    if (!alive || !*alive)
                        return;
                    if (confirm_quit()) {
                        closing_ = true;
                        editor_.remove_autosave();
                        hide();
                    }
                });
            }
        }
        // Finished while hidden: nothing will show it again, so let it go.
        auto alive_done = alive_;
        Glib::signal_idle().connect_once([this, alive_done] {
            if (alive_done && *alive_done && export_ && !export_->get_visible() && !export_->running())
                export_.reset();
        });
        if (ok) {
            toast("Exported " + Glib::path_get_basename(path), path);
            auto app = get_application();
            if (app && !is_active()) {
                auto n = Gio::Notification::create("Your video is ready");
                n->set_body(Glib::path_get_basename(path) + " finished exporting.");
                app->send_notification("export-done", n);
            }
        }
    });
    export_->signal_hide().connect([this] {
        auto alive_hide = alive_;
        Glib::signal_idle().connect_once([this, alive_hide] {
            if (alive_hide && *alive_hide && export_ && !export_->running())
                export_.reset();
        });
    });
    export_->show();
}

void MainWindow::cmd_export_again() {
    ExportSettings s;
    std::string preset;
    if (!load_last_export(s, &preset) || s.path.empty()) {
        hint("Nothing to export again yet");
        return;
    }
    if (editor_.project.duration() <= 0) {
        hint("Nothing to export: the timeline is empty");
        return;
    }
    const std::string folder = Glib::path_get_dirname(s.path);
    if (!Glib::file_test(folder, Glib::FILE_TEST_IS_DIR)) {
        hint("The export folder is missing: " + folder);
        cmd_export();
        return;
    }
    preview_->pause();
    auto project = editor_.project;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    Gtk::Dialog prog("Exporting", *this, false);
    prog.set_modal(true);
    prog.add_button("Cancel", Gtk::RESPONSE_CANCEL);
    Gtk::ProgressBar bar;
    bar.set_size_request(320, -1);
    prog.get_content_area()->pack_start(bar, Gtk::PACK_SHRINK);
    Gtk::Label lab("Exporting again to " + Glib::path_get_basename(s.path));
    lab.set_line_wrap(true);
    prog.get_content_area()->pack_start(lab, Gtk::PACK_SHRINK);
    prog.signal_response().connect([&](int) {
        *cancel = true;
        prog.hide();
    });
    prog.show_all();
    hint("Exporting again to " + Glib::path_get_basename(s.path));
    auto result = std::make_shared<ExportResult>();
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto frac = std::make_shared<std::atomic<double>>(0);
    std::thread th([project, s, cancel, result, done, frac]() mutable {
        s.progress = [cancel, frac](double f) {
            *frac = f;
            return !cancel->load();
        };
        *result = export_project(project, s);
        *done = true;
    });
    auto alive = alive_;
    while (!done->load()) {
        if (!alive || !*alive) {
            *cancel = true;
            break;
        }
        bar.set_fraction(std::clamp(frac->load(), 0.0, 1.0));
        while (Gtk::Main::events_pending()) {
            Gtk::Main::iteration();
            if (!alive || !*alive) {
                *cancel = true;
                break;
            }
        }
        if (!alive || !*alive)
            break;
        if (!prog.get_visible())
            *cancel = true;
        g_usleep(20000);
    }
    if (th.joinable())
        th.join();
    if (!alive || !*alive)
        return;
    prog.hide();
    if (result->ok)
        toast("Exported " + Glib::path_get_basename(s.path), s.path);
    else
        hint(result->cancelled ? "Export cancelled" : "Export failed: " + result->error);
}

void MainWindow::cmd_export_queue() {
    cmd_export();
    if (export_)
        export_->show_queue();
}

void MainWindow::cmd_track_motion() {
    const Clip *c = editor_.project.clip(editor_.selected());
    if (!c || c->kind != ClipKind::Media) {
        hint("Select a video clip to track");
        return;
    }
    preview_->set_track_mode(true);
    hint("Drag a box around the subject on the preview");
    static sigc::connection track_conn;
    track_conn.disconnect();
    track_conn = preview_->signal_track_box.connect([this] {
        if (!preview_->track_mode())
            return;
        preview_->set_track_mode(false);
        const Clip *src = editor_.project.clip(editor_.selected());
        if (!src)
            return;
        Gtk::Dialog d("Track Motion", *this, true);
        d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
        d.add_button("_Track", Gtk::RESPONSE_ACCEPT);
        Gtk::ComboBoxText overlays;
        int n = 0;
        for (const Track &t : editor_.project.tracks) {
            if (t.kind != TrackKind::Overlay || t.captions)
                continue;
            for (const Clip &o : t.clips) {
                if (o.kind == ClipKind::Text || o.kind == ClipKind::Image) {
                    overlays.append(std::to_string(o.id), o.name.empty() ? "Overlay" : o.name);
                    ++n;
                }
            }
        }
        if (!n) {
            message(*this, "No title or image to follow", "Add a title or image overlay first, then track again.");
            return;
        }
        overlays.set_active(0);
        d.get_content_area()->pack_start(*Gtk::manage(new Gtk::Label("Follow with")), Gtk::PACK_SHRINK);
        d.get_content_area()->pack_start(overlays, Gtk::PACK_SHRINK);
        d.show_all();
        if (d.run() != Gtk::RESPONSE_ACCEPT)
            return;
        const int oid = std::atoi(overlays.get_active_id().c_str());
        TrackRequest req;
        req.path = src->path;
        req.clip_start = src->start;
        req.clip_in = src->in;
        req.clip_out = src->out;
        req.speed = src->speed;
        req.box = preview_->track_box();
        req.project_w = editor_.project.width;
        req.project_h = editor_.project.height;
        req.fps = editor_.project.fps();
        try {
            VideoSource probe(src->path);
            req.source_w = probe.width();
            req.source_h = probe.height();
            req.box.x = int(std::lround(double(req.box.x) * req.source_w / std::max(1, req.project_w)));
            req.box.y = int(std::lround(double(req.box.y) * req.source_h / std::max(1, req.project_h)));
            req.box.w = std::max(4, int(std::lround(double(req.box.w) * req.source_w / std::max(1, req.project_w))));
            req.box.h = std::max(4, int(std::lround(double(req.box.h) * req.source_h / std::max(1, req.project_h))));
        } catch (const std::exception &) {
        }
        d.hide();
        Gtk::Dialog prog("Tracking", *this, true);
        prog.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
        Gtk::ProgressBar bar;
        prog.get_content_area()->pack_start(bar, Gtk::PACK_SHRINK);
        std::atomic<bool> stop{false};
        std::atomic<bool> done{false};
        std::atomic<double> frac{0};
        // Cancel (and the window close button) must stop the worker; hiding
        // alone is not enough because the wait loop used to be the only path
        // that set stop, and a response does not hide a Gtk::Dialog by itself.
        prog.signal_response().connect([&](int) {
            stop = true;
            prog.hide();
        });
        prog.signal_delete_event().connect([&](GdkEventAny *) {
            stop = true;
            prog.hide();
            return true;
        });
        prog.show_all();
        TrackResult result;
        std::thread th([&] {
            result = track_region(req, [&](double f) {
                frac = f;
                return !stop.load();
            }, &stop);
            done = true;
        });
        auto alive = alive_;
        while (!done.load()) {
            if (!alive || !*alive) {
                stop = true;
                break;
            }
            bar.set_fraction(frac.load());
            while (Gtk::Main::events_pending()) {
                Gtk::Main::iteration();
                if (!alive || !*alive) {
                    stop = true;
                    break;
                }
            }
            if (!alive || !*alive)
                break;
            if (!prog.get_visible())
                stop = true;
            g_usleep(20000);
        }
        if (th.joinable())
            th.join();
        if (!alive || !*alive)
            return;
        prog.hide();
        if (stop.load() || result.cancelled) {
            hint("Tracking cancelled");
            return;
        }
        if (!result.ok) {
            hint("Tracking failed: " + result.error);
            return;
        }
        editor_.edit("Track motion", [&](Project &p) {
            Clip *o = p.clip(oid);
            if (!o)
                return false;
            bake_track_keys(*o, result.samples);
            p.touch();
            return true;
        });
        hint("Motion baked onto the overlay");
    });
}

void MainWindow::cmd_project_settings() {
    Gtk::Dialog d("Project Settings", *this, true);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Apply", Gtk::RESPONSE_OK);
    auto *g = Gtk::manage(new Gtk::Grid());
    g->set_row_spacing(6);
    g->set_column_spacing(8);
    g->set_border_width(12);
    Gtk::ComboBoxText size, fps;
    const Project &p = editor_.project;
    const std::string cur = std::to_string(p.width) + "x" + std::to_string(p.height);
    for (const char *s : {"3840x2160", "2560x1440", "1920x1080", "1280x720", "1080x1920", "1080x1080"})
        size.append(s, s);
    if (!size.set_active_id(cur)) {
        size.append(cur, cur);
        size.set_active_id(cur);
    }
    const std::string fcur = std::to_string(p.fps_num) + "/" + std::to_string(p.fps_den);
    for (auto f : {std::pair<const char *, const char *>{"24000/1001", "23.976"}, {"24/1", "24"}, {"25/1", "25"},
                   {"30000/1001", "29.97"}, {"30/1", "30"}, {"50/1", "50"}, {"60000/1001", "59.94"}, {"60/1", "60"}})
        fps.append(f.first, f.second);
    if (!fps.set_active_id(fcur)) {
        fps.append(fcur, Glib::ustring::format(p.fps()));
        fps.set_active_id(fcur);
    }
    Gtk::ComboBoxText precision;
    precision.append("8", "8-bit (fastest)");
    precision.append("10", "10-bit (smooth gradients, grading, 10-bit masters)");
    precision.set_active_id(p.precision > 8 ? "10" : "8");
    auto *l1 = Gtk::manage(new Gtk::Label("Frame size"));
    auto *l2 = Gtk::manage(new Gtk::Label("Frame rate"));
    auto *l3 = Gtk::manage(new Gtk::Label("Colour precision"));
    auto *note = Gtk::manage(new Gtk::Label("10-bit is used for export and for the preview at Full quality. "
                                            "10-bit export formats always use it."));
    note->get_style_context()->add_class("dim-label");
    note->set_line_wrap(true);
    note->set_max_width_chars(48);
    note->set_xalign(0);
    for (auto *l : {l1, l2, l3})
        l->set_xalign(1);
    g->attach(*l1, 0, 0);
    g->attach(size, 1, 0);
    g->attach(*l2, 0, 1);
    g->attach(fps, 1, 1);
    g->attach(*l3, 0, 2);
    g->attach(precision, 1, 2);
    g->attach(*note, 1, 3);
    // PW1: a LUT on the whole film (preview and export).
    Gtk::FileChooserButton lut_btn("Output LUT", Gtk::FILE_CHOOSER_ACTION_OPEN);
    {
        auto f = Gtk::FileFilter::create();
        f->set_name("LUTs (.cube)");
        f->add_pattern("*.cube");
        f->add_pattern("*.CUBE");
        lut_btn.add_filter(f);
    }
    if (!p.output_lut.empty())
        lut_btn.set_filename(p.output_lut);
    auto *lut_row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    auto *lut_clear = Gtk::manage(new Gtk::Button("None"));
    lut_clear->set_tooltip_text("No output LUT");
    lut_clear->signal_clicked().connect([&lut_btn] { lut_btn.unselect_all(); });
    lut_row->pack_start(lut_btn, Gtk::PACK_EXPAND_WIDGET);
    lut_row->pack_start(*lut_clear, Gtk::PACK_SHRINK);
    auto *l4 = Gtk::manage(new Gtk::Label("Output LUT"));
    l4->set_xalign(1);
    auto *note4 = Gtk::manage(new Gtk::Label("A .cube LUT on the whole film, after every clip and track grade. "
                                             "The preview and the export both use it."));
    note4->get_style_context()->add_class("dim-label");
    note4->set_line_wrap(true);
    note4->set_max_width_chars(48);
    note4->set_xalign(0);
    g->attach(*l4, 0, 4);
    g->attach(*lut_row, 1, 4);
    g->attach(*note4, 1, 5);
    d.get_content_area()->pack_start(*g);
    d.show_all();
    if (d.run() != Gtk::RESPONSE_OK)
        return;
    int w = 0, h = 0, fn = 0, fd = 1;
    std::sscanf(size.get_active_id().c_str(), "%dx%d", &w, &h);
    std::sscanf(fps.get_active_id().c_str(), "%d/%d", &fn, &fd);
    const int prec = precision.get_active_id() == "10" ? 10 : 8;
    const std::string lut = lut_btn.get_filename();
    if (w < 16 || h < 16 || fn <= 0 || fd <= 0)
        return;
    if (!lut.empty() && lut != p.output_lut) {
        std::string err;
        if (!cached_cube(lut, &err)) {
            Gtk::MessageDialog m(*this, "This LUT can't be read", false, Gtk::MESSAGE_WARNING);
            m.set_secondary_text(err);
            m.run();
            return;
        }
    }
    editor_.edit("Project settings", [=](Project &pr) {
        if (pr.width == w && pr.height == h && pr.fps_num == fn && pr.fps_den == fd && pr.precision == prec &&
            pr.output_lut == lut)
            return false;
        pr.output_lut = lut;
        pr.width = w & ~1;
        pr.height = h & ~1;
        pr.fps_num = fn;
        pr.fps_den = fd;
        pr.precision = prec;
        return true;
    });
}

void MainWindow::check_recovery() {
    auto list = Editor::find_recoveries();
    for (const auto &r : list) {
        const std::string name = r.original.empty() ? "Untitled project" : Glib::path_get_basename(r.original);
        // What is in the autosave: counts and a picture from it.
        Project saved;
        std::string err;
        const bool readable = load_project(r.autosave, saved, &err);
        int clips = 0, tracks = 0;
        for (const auto &t : saved.tracks) {
            clips += int(t.clips.size());
            tracks += t.clips.empty() ? 0 : 1;
        }
        Gtk::Dialog d("Recover your work", *this, true);
        d.get_style_context()->add_class("lve-recovery");
        d.set_resizable(false);
        auto *body = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 16));
        body->set_border_width(18);
        auto *thumb = Gtk::manage(new Gtk::DrawingArea());
        thumb->set_size_request(224, 126);
        auto pb = std::make_shared<Glib::RefPtr<Gdk::Pixbuf>>();
        auto gen = std::make_shared<std::atomic<std::uint64_t>>(1);
        auto rgba = std::make_shared<ui::FrameRgba>();
        auto mtx = std::make_shared<std::mutex>();
        Glib::Dispatcher thumb_ready;
        std::thread thumb_thread;
        thumb_ready.connect([thumb, pb, rgba, mtx] {
            ui::FrameRgba copy;
            {
                std::lock_guard<std::mutex> lock(*mtx);
                copy = *rgba;
            }
            *pb = ui::pixbuf_from_rgba(copy);
            thumb->queue_draw();
        });
        if (readable && saved.duration() > 0) {
            Project snap;
            History::assign_sharing(snap, saved);
            const Micros at = snap.duration() / 3;
            thumb_thread = std::thread([snap, at, gen, rgba, mtx, &thumb_ready] {
                ui::FrameRgba made = ui::frame_rgba(snap, at, 224);
                if (gen->load() != 1)
                    return;
                {
                    std::lock_guard<std::mutex> lock(*mtx);
                    *rgba = std::move(made);
                }
                thumb_ready.emit();
            });
        }
        thumb->signal_draw().connect([pb](const Cairo::RefPtr<Cairo::Context> &cr) {
            theme::rounded_rect(cr, 0, 0, 224, 126, 8);
            cr->clip();
            cr->set_source_rgb(0.10, 0.12, 0.15);
            cr->paint();
            if (*pb) {
                Gdk::Cairo::set_source_pixbuf(cr, *pb, 0, (126 - (*pb)->get_height()) / 2.0);
                cr->paint();
            } else {
                theme::draw_mark(cr, 224 / 2.0 - 24, 126 / 2.0 - 24, 48);
            }
            return true;
        });
        thumb->set_valign(Gtk::ALIGN_START);
        body->pack_start(*thumb, Gtk::PACK_SHRINK);
        auto *col = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6));
        auto *title = Gtk::manage(new Gtk::Label("We saved your work"));
        title->get_style_context()->add_class("big-title");
        title->set_xalign(0);
        col->pack_start(*title, Gtk::PACK_SHRINK);
        auto *what = Gtk::manage(new Gtk::Label());
        what->set_markup("<b>" + Glib::Markup::escape_text(name) + "</b>");
        what->set_xalign(0);
        col->pack_start(*what, Gtk::PACK_SHRINK);
        std::string detail = "Autosaved " + r.when;
        if (readable)
            detail += "\n" + std::to_string(clips) + (clips == 1 ? " clip" : " clips") + " on " + std::to_string(tracks) +
                      (tracks == 1 ? " track" : " tracks") + "  \u00b7  " +
                      format_time(saved.duration(), saved.fps()) + " long";
        col->pack_start(*dim_text(detail), Gtk::PACK_SHRINK);
        col->pack_start(*dim_text("The editor closed before this was saved. Recover it to keep working, "
                                  "then save it.", true),
                        Gtk::PACK_SHRINK);
        body->pack_start(*col, Gtk::PACK_EXPAND_WIDGET);
        d.get_content_area()->pack_start(*body, Gtk::PACK_EXPAND_WIDGET);
        auto *later = d.add_button("Ask me later", Gtk::RESPONSE_CANCEL);
        auto *fresh = d.add_button("Start fresh", Gtk::RESPONSE_NO);
        auto *recover = d.add_button("Recover", Gtk::RESPONSE_YES);
        recover->get_style_context()->add_class("accent");
        fresh->set_tooltip_text("Delete this autosave and start with an empty project");
        later->set_tooltip_text("Keep the autosave; you'll be asked next time");
        d.set_default_response(Gtk::RESPONSE_YES);
        d.show_all();
        recover->grab_focus();
        const int res = d.run();
        d.hide();
        gen->store(0);
        if (thumb_thread.joinable())
            thumb_thread.join();
        if (res == Gtk::RESPONSE_NO) {
            Editor::discard_recovery(r);
        } else if (res == Gtk::RESPONSE_YES) {
            std::string error;
            std::vector<std::string> missing;
            if (!editor_.load(r.autosave, &error, &missing, false)) {
                message(*this, "Could not recover", error);
                continue;
            }
            // Recovered work is unsaved: it belongs to the original file name
            // (or none) and must be saved by the user.
            editor_.adopt_recovery(r.original);
            // Our own autosave first, so a crash now still has a copy.
            editor_.autosave();
            Editor::discard_recovery(r);
            timeline_->zoom_to_fit();
            preview_->seek(0);
            toast("Recovered. Save to keep the changes.");
            break;
        }
    }
}

bool MainWindow::autosave_tick() {
    editor_.autosave();
    update_status();
    return true;
}

bool MainWindow::on_delete_event(GdkEventAny *) {
    // Closing the window in fullscreen leaves fullscreen and carries on
    // closing (review-1 B9); it used to only leave fullscreen.
    if (fullscreen_)
        cmd_fullscreen();
    if (!opt_.bench_out.empty() || confirm_quit()) {
        closing_ = true;
        editor_.remove_autosave();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- editing

void MainWindow::cmd_split() {
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    const int id = editor_.selected();
    const Clip *c = editor_.project.clip(id);
    if (c && c->covers(t) && t > c->start) {
        const bool linked = timeline_->linked;
        editor_.edit("Split", [=](Project &p) { return p.editable(id) && p.split(id, t, linked) != 0; });
        return;
    }
    int n = 0;
    editor_.edit("Split all", [&](Project &p) {
        n = p.split_all(t);
        return n > 0;
    });
    hint(n ? "Split " + count_of(std::size_t(n), "clip", "clips") + " at " + format_time(t, editor_.project.fps())
           : "No clip under the playhead to split");
}

void MainWindow::cmd_speed(double speed) {
    const int id = editor_.selected();
    const Clip *c = editor_.project.clip(id);
    if (!c || c->kind != ClipKind::Media) {
        hint("Select a video or audio clip to change its speed");
        return;
    }
    const bool linked = timeline_->linked;
    if (editor_.edit("Clip speed", [=](Project &p) { return p.set_speed(id, speed, linked); }))
        hint("Speed " + std::to_string(int(std::lround(speed * 100))) + " %" +
             (speed != 1.0 ? " \u00b7 the sound keeps its pitch" : ""));
}

void MainWindow::cmd_freeze() {
    const Project &p = editor_.project;
    const Micros t = p.frame_floor(editor_.playhead());
    int id = editor_.selected();
    const Clip *c = p.clip(id);
    if (!c || !c->covers(t)) {
        // The top picture clip under the playhead.
        id = 0;
        for (const auto &tr : p.tracks)
            if (tr.picture())
                for (const auto &cl : tr.clips)
                    if (cl.kind == ClipKind::Media && cl.covers(t) && cl.hold == 0)
                        id = cl.id;
        c = p.clip(id);
    }
    if (!c || c->kind != ClipKind::Media || !p.track_of(id)->picture()) {
        hint("Put the playhead over a video clip to freeze its frame");
        return;
    }
    int made = 0;
    editor_.edit("Freeze frame", [&](Project &q) {
        made = q.freeze_frame(id, t, 2 * kSecond);
        return made != 0;
    });
    if (made) {
        editor_.select(made);
        hint("Freeze frame: 2 s hold. Drag its edges to change how long it holds.");
    } else {
        hint("Can't freeze here (locked track or no room)");
    }
}

void MainWindow::cmd_captions_import() {
    Gtk::FileChooserDialog d(*this, "Import Captions", Gtk::FILE_CHOOSER_ACTION_OPEN);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Import", Gtk::RESPONSE_ACCEPT);
    auto srt = Gtk::FileFilter::create();
    srt->set_name("Captions (.srt, .vtt)");
    srt->add_pattern("*.srt");
    srt->add_pattern("*.SRT");
    srt->add_pattern("*.vtt");
    srt->add_pattern("*.VTT");
    srt->add_mime_type("application/x-subrip");
    srt->add_mime_type("text/vtt");
    d.add_filter(srt);
    auto all = Gtk::FileFilter::create();
    all->set_name("All files");
    all->add_pattern("*");
    d.add_filter(all);
    d.set_current_folder(start_folder(editor_.path()));
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    const std::string path = d.get_filename();
    d.hide();
    std::string text;
    try {
        text = Glib::file_get_contents(path);
    } catch (const Glib::Error &e) {
        message(*this, "Couldn't read the captions", e.what());
        return;
    }
    if (!g_utf8_validate(text.data(), gssize(text.size()), nullptr)) {
        // Old files are often Windows-1252.
        try {
            text = Glib::convert(text, "UTF-8", "WINDOWS-1252");
        } catch (const Glib::Error &) {
            message(*this, "Couldn't read the captions", "The file is not UTF-8 text.");
            return;
        }
    }
    int skipped = 0;
    const auto cues = parse_captions(text, path, &skipped);
    if (cues.empty()) {
        message(*this, "No captions found", Glib::path_get_basename(path) + " has no captions this editor can read.");
        return;
    }
    int added = 0;
    editor_.edit("Import captions", [&](Project &p) {
        added = import_captions(p, cues);
        return added > 0;
    });
    if (added < 0) {
        message(*this, "No room for a captions track", "Remove a title track (there can be 4) and try again.");
        return;
    }
    std::string h = "Imported " + count_of(std::size_t(added), "caption", "captions") + " from " + Glib::path_get_basename(path);
    if (skipped || added < int(cues.size()))
        h += " (" + std::to_string(int(cues.size()) - added + skipped) + " skipped: unreadable or no room)";
    hint(h);
    if (const int ct = caption_track(editor_.project))
        if (!editor_.project.track(ct)->clips.empty())
            editor_.select(editor_.project.track(ct)->clips.front().id);
}

void MainWindow::cmd_captions_export() {
    const auto cues = caption_cues(editor_.project);
    if (cues.empty()) {
        hint("No captions to export");
        return;
    }
    Gtk::FileChooserDialog d(*this, "Export Captions", Gtk::FILE_CHOOSER_ACTION_SAVE);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Save", Gtk::RESPONSE_ACCEPT);
    d.set_do_overwrite_confirmation(true);
    d.set_current_folder(start_folder(editor_.path()));
    std::string base = editor_.path().empty() ? "Captions" : Glib::path_get_basename(editor_.path());
    if (base.size() > 4 && base.substr(base.size() - 4) == ".lve")
        base.resize(base.size() - 4);
    d.set_current_name(base + ".srt");
    auto vtt = Gtk::FileFilter::create();
    vtt->set_name("WebVTT captions (.vtt)");
    vtt->add_pattern("*.vtt");
    d.add_filter(vtt);
    auto srt = Gtk::FileFilter::create();
    srt->set_name("SubRip captions (.srt)");
    srt->add_pattern("*.srt");
    d.add_filter(srt);
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    std::string path = d.get_filename();
    d.hide();
    const bool as_vtt = (path.size() >= 4 && g_ascii_strcasecmp(path.c_str() + path.size() - 4, ".vtt") == 0) ||
                        (d.get_filter() && d.get_filter()->get_name() == "WebVTT captions (.vtt)");
    if (as_vtt) {
        if (path.size() < 4 || g_ascii_strcasecmp(path.c_str() + path.size() - 4, ".vtt") != 0)
            path += ".vtt";
    } else if (path.size() < 4 || g_ascii_strcasecmp(path.c_str() + path.size() - 4, ".srt") != 0) {
        path += ".srt";
    }
    try {
        Glib::file_set_contents(path, as_vtt ? write_vtt(cues) : write_srt(cues));
    } catch (const Glib::Error &e) {
        message(*this, "Couldn't save the captions", e.what());
        return;
    }
    hint("Saved " + count_of(cues.size(), "caption", "captions") + " to " + Glib::path_get_basename(path));
}

// FW8: sequences.
void MainWindow::refresh_sequences() {
    const Project &p = editor_.project;
    std::string key = std::to_string(p.sequence_id) + ":";
    for (int id : p.sequence_ids())
        key += std::to_string(id) + "=" + p.sequence_title(id) + "|";
    if (key == seq_key_)
        return;
    seq_key_ = key;
    seq_updating_ = true;
    seq_combo_.remove_all();
    for (int id : p.sequence_ids())
        seq_combo_.append(std::to_string(id), p.sequence_title(id));
    seq_combo_.set_active_id(std::to_string(p.sequence_id));
    seq_combo_.set_visible(p.sequence_ids().size() > 1);
    seq_updating_ = false;
}

void MainWindow::open_sequence_ui(int id) {
    preview_->pause();
    editor_.select(0);
    const std::string name = editor_.project.sequence_title(id);
    if (editor_.switch_sequence(id)) {
        preview_->seek(0);
        hint("Editing \u201c" + name + "\u201d");
    }
}

void MainWindow::cmd_new_sequence(bool duplicate) {
    int id = 0;
    const int cur = editor_.project.sequence_id;
    editor_.edit(duplicate ? "Duplicate sequence" : "New sequence", [&](Project &p) {
        id = duplicate ? p.duplicate_sequence(cur, "") : p.new_sequence("");
        return id != 0;
    });
    if (id)
        open_sequence_ui(id);
}

void MainWindow::cmd_rename_sequence() {
    Gtk::Dialog d("Rename Sequence", *this, true);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Rename", Gtk::RESPONSE_OK);
    d.set_default_response(Gtk::RESPONSE_OK);
    Gtk::Entry e;
    e.set_text(editor_.project.sequence_name);
    e.set_activates_default(true);
    e.set_width_chars(28);
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    box->set_border_width(14);
    box->pack_start(e, Gtk::PACK_SHRINK);
    d.get_content_area()->pack_start(*box, Gtk::PACK_EXPAND_WIDGET);
    d.show_all();
    if (d.run() != Gtk::RESPONSE_OK)
        return;
    const std::string name = e.get_text();
    const int id = editor_.project.sequence_id;
    if (!name.empty())
        editor_.edit("Rename sequence", [&](Project &p) { return p.rename_sequence(id, name); });
}

void MainWindow::cmd_delete_sequence() {
    const Project &p0 = editor_.project;
    const int id = p0.sequence_id;
    if (p0.sequences.empty())
        return;
    if (p0.sequence_used(id)) {
        message(*this, "\u201c" + p0.sequence_name + "\u201d is used in another sequence",
                "Delete the nested clips that play it first.");
        return;
    }
    const std::string name = p0.sequence_name;
    int other = 0;
    for (int s : p0.sequence_ids())
        if (s != id && !other)
            other = s;
    editor_.select(0);
    if (editor_.edit("Delete sequence", [&](Project &p) { return p.open_sequence(other) && p.delete_sequence(id); }))
        hint("Deleted \u201c" + name + "\u201d (Undo brings it back)");
}

void MainWindow::cmd_nest_selected() {
    const auto ids = editor_.selection();
    int sid = 0;
    editor_.edit("Nest clips", [&](Project &p) {
        sid = p.nest_clips(ids, "");
        return sid != 0;
    });
    if (sid) {
        hint("Nested into \u201c" + editor_.project.sequence_title(sid) + "\u201d: pick it in the Sequence list to edit it");
        editor_.select(0);
    } else {
        hint("Couldn't nest those clips (locked tracks?)");
    }
}

void MainWindow::rebuild_nest_menu() {
    for (auto *w : nest_menu_->get_children())
        nest_menu_->remove(*w);
    const Project &p = editor_.project;
    bool any = false;
    for (int id : p.sequence_ids()) {
        if (id == p.sequence_id || p.sequence_contains(id, p.sequence_id) || p.sequence_duration(id) <= 0)
            continue;
        auto *mi = Gtk::manage(new Gtk::MenuItem(p.sequence_title(id)));
        mi->signal_activate().connect([this, id] { cmd_insert_sequence(id); });
        nest_menu_->append(*mi);
        any = true;
    }
    if (!any) {
        auto *mi = Gtk::manage(new Gtk::MenuItem("(no other sequence with clips)"));
        mi->set_sensitive(false);
        nest_menu_->append(*mi);
    }
    nest_menu_->show_all();
}

void MainWindow::cmd_insert_sequence(int id) {
    const Project &p0 = editor_.project;
    int vt = 0, at = 0;
    for (const Track &t : p0.tracks) {
        if (t.locked || t.captions)
            continue;
        if (t.kind == TrackKind::Video && !vt)
            vt = t.id;
        if (t.kind == TrackKind::Audio && !at)
            at = t.id;
    }
    // Sound only when the sequence has some.
    bool sound = false;
    {
        const Project q = p0.with_sequence_open(id);
        for (const Track &t : q.tracks)
            sound |= t.kind == TrackKind::Audio && !t.clips.empty();
    }
    if (!sound)
        at = 0;
    const Micros t = p0.frame_floor(editor_.playhead());
    int nid = 0;
    editor_.edit("Insert sequence", [&](Project &p) {
        nid = p.nest_sequence(id, vt, at, t);
        return nid != 0;
    });
    if (nid) {
        editor_.select(nid);
        hint("Inserted \u201c" + p0.sequence_title(id) + "\u201d as one clip");
    } else {
        hint("Couldn't insert that sequence here");
    }
}

// FW6: open a bin file in the source monitor.
void MainWindow::open_source(const std::string &path, Micros in, Micros out, Micros pos) {
    const MediaItem *m = editor_.project.media_item(path);
    if (!m) {
        hint("That file isn't in the bin");
        return;
    }
    if (!Glib::file_test(path, Glib::FILE_TEST_EXISTS)) {
        hint("\u201c" + m->name + "\u201d is missing: relink it first");
        return;
    }
    if (!source_->get_visible() && saved_bin_w_ < 0) {
        saved_bin_w_ = top_left_.get_position();
        saved_right_w_ = top_right_.get_position();
    }
    source_->set_tracks(editor_.project);
    source_->open(*m, editor_.project.fps(), in, out, pos);
    source_->grab_focus();
    update_actions();
}

// Insert (,) or overwrite (.) the source monitor's In-Out at the playhead
// (or the timeline's In point when set) on its target tracks. With both
// timeline In and Out set and no source Out, the timeline range sets the
// length (three-point editing).
void MainWindow::cmd_source_edit(bool overwrite) {
    if (!source_ || !source_->loaded()) {
        hint("Open a file in the source monitor first (right-click it in the bin)");
        return;
    }
    const Project &p0 = editor_.project;
    const MediaItem m = source_->media();
    const int vt = source_->picture_target(), at_ = source_->sound_target();
    if (!vt && !at_) {
        hint("Pick a track for the picture or the sound under the source monitor");
        return;
    }
    const Micros at = p0.in_point >= 0 ? p0.in_point : p0.frame_floor(editor_.playhead());
    Clip c;
    c.kind = m.type == MediaType::Image ? ClipKind::Image : ClipKind::Media;
    c.path = m.path;
    c.name = m.name;
    c.in = m.type == MediaType::Image ? 0 : source_->in();
    Micros len = source_->out() - source_->in();
    if (!source_->out_marked() && p0.in_point >= 0 && p0.out_point > p0.in_point)
        len = p0.out_point - p0.in_point;
    if (m.type != MediaType::Image && m.duration > 0)
        len = std::min(len, m.duration - c.in);
    len = std::max(len, p0.frame_time(1));
    c.out = c.in + len;
    c.source_length = m.type == MediaType::Image ? 0 : m.duration;
    if (m.type == MediaType::Image) {
        c.fit = m.width >= p0.width / 2 || m.height >= p0.height / 2;
        if (!c.fit) {
            c.xf.x = (p0.width - m.width) / 2.0;
            c.xf.y = (p0.height - m.height) / 2.0;
        }
    }
    int id = 0;
    const bool ok = editor_.edit(overwrite ? "Overwrite" : "Insert", [&](Project &p) {
        id = p.three_point(c, vt, at_, at, overwrite);
        return id != 0;
    });
    if (!ok) {
        hint(overwrite ? "Couldn't overwrite there (a locked track or a clip in the way)"
                       : "Couldn't insert there (a locked track or a linked clip on one)");
        return;
    }
    editor_.select(id);
    preview_->seek(at + len);
    hint(std::string(overwrite ? "Overwrote " : "Inserted ") + format_time(len, p0.fps()) + " of " + m.name);
}

// Shift+F: open the clip under the playhead in the source monitor at the
// same frame, with its In and Out marked.
void MainWindow::cmd_match_frame() {
    const Project &p = editor_.project;
    const Micros t = editor_.playhead();
    const Clip *c = p.clip(editor_.selected());
    if (!c || !c->covers(t) || (c->kind != ClipKind::Media && c->kind != ClipKind::Image)) {
        c = nullptr;
        const auto layers = p.layers_at(t);
        for (auto it = layers.rbegin(); it != layers.rend() && !c; ++it)
            if (!it->outgoing && it->clip && (it->clip->kind == ClipKind::Media || it->clip->kind == ClipKind::Image) &&
                !it->track->hidden)
                c = it->clip;
        if (!c)
            for (const Track &tr : p.tracks)
                if (tr.kind == TrackKind::Audio)
                    for (const Clip &x : tr.clips)
                        if (!c && x.covers(t))
                            c = &x;
    }
    if (!c) {
        hint("No clip under the playhead to match");
        return;
    }
    const Clip copy = *c;
    open_source(copy.path, copy.kind == ClipKind::Image ? -1 : copy.in, copy.kind == ClipKind::Image ? -1 : copy.out,
                copy.kind == ClipKind::Image ? 0 : copy.source_time(t));
    if (source_->loaded())
        hint("Match frame: " + copy.name + " at " + format_timecode(source_->position(), source_->media().fps > 1 ? source_->media().fps : p.fps()));
}

// Replace the selected clip's media with the source monitor's file, from
// its In point (or where it is parked), keeping the clip's place and length.
void MainWindow::cmd_replace_clip() {
    const int id = editor_.selected();
    if (!source_ || !source_->loaded() || !editor_.project.clip(id)) {
        hint("Select a clip and open the replacement in the source monitor");
        return;
    }
    const MediaItem m = source_->media();
    const Micros from = source_->in() > 0 || source_->out_marked() ? source_->in() : source_->position();
    const bool ok = editor_.edit("Replace clip", [&](Project &p) { return p.replace_media(id, m, from); });
    hint(ok ? "Replaced with " + m.name : "Couldn't replace: the new file is too short or has no picture/sound for that track");
}

// FW5: EDL (one file per track), FCPXML or OTIO.
void MainWindow::cmd_export_edit(int kind) {
    const Project &p = editor_.project;
    const auto tracks = edl_tracks(p);
    if (tracks.empty()) {
        hint("Nothing to hand off: no media clips on the timeline");
        return;
    }
    static const char *ext[] = {".edl", ".fcpxml", ".otio"};
    static const char *title[] = {"Export EDL", "Export Final Cut Pro XML", "Export OpenTimelineIO"};
    Gtk::FileChooserDialog d(*this, title[kind], Gtk::FILE_CHOOSER_ACTION_SAVE);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Save", Gtk::RESPONSE_ACCEPT);
    d.set_do_overwrite_confirmation(true);
    d.set_current_folder(start_folder(editor_.path()));
    std::string base = editor_.path().empty() ? "Edit" : Glib::path_get_basename(editor_.path());
    if (base.size() > 4 && base.substr(base.size() - 4) == ".lve")
        base.resize(base.size() - 4);
    d.set_current_name(base + ext[kind]);
    if (kind == 0 && tracks.size() > 1) {
        auto *note = Gtk::manage(new Gtk::Label("One EDL per track: \u201cname - Video 1.edl\u201d and so on. "
                                                "Effects, grades and titles don't travel."));
        note->set_line_wrap(true);
        d.set_extra_widget(*note);
        note->show();
    }
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    std::string path = d.get_filename();
    d.hide();
    const std::size_t el = std::strlen(ext[kind]);
    if (path.size() < el || g_ascii_strcasecmp(path.c_str() + path.size() - el, ext[kind]) != 0)
        path += ext[kind];
    std::string stem = Glib::path_get_basename(path);
    stem.resize(stem.size() - el);
    std::vector<std::string> written;
    try {
        if (kind == 0) {
            bool markers = true;
            for (int id : tracks) {
                std::string f = path;
                if (tracks.size() > 1) {
                    std::string tn = p.track(id)->name;
                    for (char &c : tn)
                        if (c == '/')
                            c = '-';
                    f = Glib::build_filename(Glib::path_get_dirname(path), stem + " - " + tn + ".edl");
                }
                Glib::file_set_contents(f, export_edl(p, id, stem + " " + p.track(id)->name, markers));
                markers = false;  // markers once, with the bottom track
                written.push_back(Glib::path_get_basename(f));
            }
        } else {
            Glib::file_set_contents(path, kind == 1 ? export_fcpxml(p, stem) : export_otio(p, stem));
            written.push_back(Glib::path_get_basename(path));
        }
    } catch (const Glib::Error &e) {
        message(*this, "Couldn't save the edit", e.what());
        return;
    }
    hint(written.size() == 1 ? "Saved " + written[0]
                             : "Saved " + std::to_string(written.size()) + " EDLs: " + written.front() + " \u2026");
}

void MainWindow::cmd_import_edl() {
    Gtk::FileChooserDialog d(*this, "Import an EDL", Gtk::FILE_CHOOSER_ACTION_OPEN);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Import", Gtk::RESPONSE_ACCEPT);
    d.set_current_folder(start_folder(editor_.path()));
    auto f = Gtk::FileFilter::create();
    f->set_name("Edit decision lists (*.edl)");
    f->add_pattern("*.edl");
    f->add_pattern("*.EDL");
    d.add_filter(f);
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    const std::string path = d.get_filename();
    d.hide();
    std::string text;
    try {
        text = Glib::file_get_contents(path);
    } catch (const Glib::Error &e) {
        message(*this, "Couldn't read the EDL", e.what());
        return;
    }
    std::set<std::string> before;
    for (const auto &m : editor_.project.media)
        before.insert(m.path);
    EdlReport r;
    const bool ok = editor_.edit("Import EDL", [&](Project &p) { return import_edl(p, text, Glib::path_get_dirname(path), r); });
    if (!ok) {
        message(*this, "Couldn't import the EDL", r.error);
        return;
    }
    for (const auto &m : editor_.project.media)
        if (!before.count(m.path))
            editor_.analyzer.add(m);
    std::string msg = "Imported " + count_of(std::size_t(r.clips), "clip", "clips") + " onto " +
                      count_of(r.tracks.size(), "new track", "new tracks");
    if (r.missing)
        msg += "; " + std::to_string(r.missing) + " offline (File \u203a Relink Missing Media)";
    if (r.skipped)
        msg += "; " + count_of(std::size_t(r.skipped), "event", "events") + " skipped";
    hint(msg);
}

void MainWindow::cmd_caption_add() {
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    int made = 0;
    editor_.edit("Add caption", [&](Project &p) {
        int ct = caption_track(p);
        if (!ct) {
            if (p.count_tracks(TrackKind::Overlay) >= Project::kMaxOverlayTracks)
                return false;
            ct = p.add_track_sorted(TrackKind::Overlay, "Captions");
            if (!ct)
                return false;
            p.track(ct)->captions = true;
        }
        // As long as the gap allows, up to 2.5 s.
        Micros len = 2500000;
        for (const auto &k : p.track(ct)->clips) {
            if (k.covers(t))
                return false;
            if (k.start > t)
                len = std::min(len, k.start - t);
        }
        if (len < p.frame_time(1))
            return false;
        made = p.add_clip(ct, make_caption("Caption", t, len));
        return made != 0;
    });
    if (made) {
        editor_.select(made);
        inspector_->show_text_tab();
        hint("Type the caption in the inspector");
    } else {
        hint("No room for a caption at the playhead");
    }
}

void MainWindow::cmd_caption_style() {
    const int ct = caption_track(editor_.project);
    if (!ct)
        return;
    const Track &tr = *editor_.project.track(ct);
    TextStyle s = tr.caption_style;
    Gtk::Dialog d("Caption Style", *this, true);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Apply", Gtk::RESPONSE_OK);
    auto *g = Gtk::manage(new Gtk::Grid());
    g->set_row_spacing(8);
    g->set_column_spacing(10);
    g->set_border_width(14);
    Gtk::FontButton font;
    font.set_use_size(false);
    font.set_show_size(false);
    font.set_font_name(s.font + (s.bold ? " Bold" : "") + (s.italic ? " Italic" : "") + " 12");
    auto size_adj = Gtk::Adjustment::create(s.size, 12, 160, 1, 10);
    Gtk::SpinButton size(size_adj, 1, 0);
    Gtk::ColorButton color, box_color, outline;
    auto rgba = [](std::uint32_t argb) {
        Gdk::RGBA c;
        c.set_rgba(((argb >> 16) & 255) / 255.0, ((argb >> 8) & 255) / 255.0, (argb & 255) / 255.0, (argb >> 24) / 255.0);
        return c;
    };
    auto argb = [](const Gdk::RGBA &c) {
        auto b = [](double v) { return std::uint32_t(std::lround(std::clamp(v, 0.0, 1.0) * 255)); };
        return (b(c.get_alpha()) << 24) | (b(c.get_red()) << 16) | (b(c.get_green()) << 8) | b(c.get_blue());
    };
    color.set_rgba(rgba(s.color));
    box_color.set_use_alpha(true);
    box_color.set_rgba(rgba(s.box_color));
    outline.set_rgba(rgba(s.outline));
    Gtk::CheckButton box("Box behind the words"), shadow("Drop shadow");
    box.set_active(s.box);
    shadow.set_active(s.shadow);
    auto ow_adj = Gtk::Adjustment::create(s.outline_width, 0, 12, 0.5, 1);
    Gtk::SpinButton ow(ow_adj, 0.5, 1);
    Gtk::ComboBoxText place;
    place.append("0", "Bottom");
    place.append("1", "Top");
    place.set_active_id(std::to_string(tr.caption_place));
    int row = 0;
    auto add = [&](const char *label, Gtk::Widget &w) {
        auto *l = Gtk::manage(new Gtk::Label(label));
        l->set_xalign(0);
        g->attach(*l, 0, row);
        g->attach(w, 1, row);
        ++row;
    };
    add("Font", font);
    add("Size (at 1080p)", size);
    add("Text colour", color);
    add("Outline", outline);
    add("Outline width", ow);
    g->attach(box, 1, row++);
    add("Box colour", box_color);
    g->attach(shadow, 1, row++);
    add("Position", place);
    auto *note = Gtk::manage(new Gtk::Label("Applies to every caption. Sizes scale with the project's frame size."));
    note->get_style_context()->add_class("dim-label");
    note->set_xalign(0);
    g->attach(*note, 0, row++, 2, 1);
    d.get_content_area()->pack_start(*g);
    d.show_all();
    if (d.run() != Gtk::RESPONSE_OK)
        return;
    {
        Pango::FontDescription fd(font.get_font_name());
        s.font = fd.get_family().empty() ? "Sans" : std::string(fd.get_family());
        s.bold = fd.get_weight() >= Pango::WEIGHT_SEMIBOLD;
        s.italic = fd.get_style() != Pango::STYLE_NORMAL;
    }
    s.size = size.get_value();
    s.color = argb(color.get_rgba());
    s.box_color = argb(box_color.get_rgba());
    s.outline = argb(outline.get_rgba());
    s.outline_width = ow.get_value();
    s.box = box.get_active();
    s.shadow = shadow.get_active();
    const int pl = place.get_active_id() == "1" ? 1 : 0;
    editor_.edit("Caption style", [&](Project &p) {
        Track *t = p.track(ct);
        if (!t)
            return false;
        t->caption_style = s;
        t->caption_place = pl;
        p.touch();
        return true;
    });
}

void MainWindow::cmd_voice_over() {
    if (vo_dialog_) {
        vo_dialog_->present();
        return;
    }
    vo_dialog_ = std::make_unique<Gtk::Dialog>("Record Voice-Over", *this, false);
    Gtk::Dialog &d = *vo_dialog_;
    d.set_resizable(false);
    d.get_style_context()->add_class("lve-voice-over");
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 10));
    box->set_border_width(16);
    auto *intro = Gtk::manage(new Gtk::Label(
        "Records from the default microphone, starting at the playhead. The take goes on a free audio "
        "track when you stop."));
    intro->set_line_wrap(true);
    intro->set_max_width_chars(42);
    intro->set_xalign(0);
    box->pack_start(*intro, Gtk::PACK_SHRINK);
    auto *meter = Gtk::manage(new Gtk::LevelBar());
    meter->set_min_value(0);
    meter->set_max_value(1);
    meter->set_size_request(300, 12);
    box->pack_start(*meter, Gtk::PACK_SHRINK);
    auto *time = Gtk::manage(new Gtk::Label("Ready"));
    time->set_xalign(0);
    time->get_style_context()->add_class("dim-label");
    box->pack_start(*time, Gtk::PACK_SHRINK);
    auto *play = Gtk::manage(new Gtk::CheckButton("Play the video while recording (its sound is muted)"));
    play->set_active(true);
    box->pack_start(*play, Gtk::PACK_SHRINK);
    auto *rec = Gtk::manage(new Gtk::Button("\u25cf  Record"));
    rec->get_style_context()->add_class("suggested-action");
    box->pack_start(*rec, Gtk::PACK_SHRINK);
    d.get_content_area()->pack_start(*box);
    auto start_time = std::make_shared<Micros>(0);
    auto path = std::make_shared<std::string>();
    auto timer = std::make_shared<sigc::connection>();

    auto finish = [this, rec, time, play, start_time, path, timer, meter]() {
        if (!recorder_ || !recorder_->running())
            return;
        timer->disconnect();
        std::string err;
        const bool ok = recorder_->stop(&err);
        if (play->get_active()) {
            preview_->pause();
            preview_->mute_monitor(false);
        }
        meter->set_value(0);
        rec->set_label("\u25cf  Record");
        rec->get_style_context()->remove_class("destructive-action");
        rec->get_style_context()->add_class("suggested-action");
        play->set_sensitive(true);
        if (!ok) {
            time->set_text(err);
            return;
        }
        std::string ierr;
        if (!editor_.import(*path, &ierr)) {
            time->set_text("Recorded, but couldn't add it: " + ierr);
            return;
        }
        const int id = editor_.place(*path, *start_time);
        if (id) {
            editor_.select(id);
            time->set_text("Added \u201c" + Glib::path_get_basename(*path) + "\u201d at " +
                           format_time(*start_time, editor_.project.fps()));
            hint("Voice-over added on an audio track");
        } else {
            time->set_text("Saved " + Glib::path_get_basename(*path) +
                           " in the media bin (no free audio track at the playhead)");
        }
    };
    rec->signal_clicked().connect([this, rec, time, play, start_time, path, timer, meter, finish] {
        if (recorder_ && recorder_->running()) {
            finish();
            return;
        }
        // Where takes go: a Voice-overs folder by the project (or in Videos).
        std::string dir;
        if (!editor_.path().empty())
            dir = Glib::build_filename(Glib::path_get_dirname(editor_.path()), "Voice-overs");
        else {
            const char *videos = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
            dir = Glib::build_filename(videos ? videos : Glib::get_home_dir(), "Voice-overs");
        }
        g_mkdir_with_parents(dir.c_str(), 0755);
        const std::string stamp = Glib::DateTime::create_now_local().format("%Y-%m-%d %H-%M-%S");
        *path = Glib::build_filename(dir, "Voice-over " + stamp + ".wav");
        *start_time = editor_.project.frame_floor(editor_.playhead());
        if (!recorder_)
            recorder_ = std::make_unique<lve::Recorder>();
        lve::Recorder::Options o;
        o.path = *path;
        std::string err;
        if (!recorder_->start(o, &err)) {
            time->set_text(err);
            return;
        }
        if (play->get_active()) {
            preview_->mute_monitor(true);
            preview_->play(1.0);
        }
        play->set_sensitive(false);
        rec->set_label("\u25a0  Stop");
        rec->get_style_context()->remove_class("suggested-action");
        rec->get_style_context()->add_class("destructive-action");
        auto rec_alive = alive_;
        *timer = Glib::signal_timeout().connect([this, rec_alive, time, meter, finish] {
            if (!rec_alive || !*rec_alive)
                return false;
            if (!recorder_ || !recorder_->running()) {
                finish();
                return false;
            }
            const float l = recorder_->take_level();
            meter->set_value(std::max<double>(l, meter->get_value() * 0.85));
            char buf[64];
            const double s = recorder_->seconds();
            std::snprintf(buf, sizeof buf, "Recording  %d:%04.1f", int(s) / 60, std::fmod(s, 60.0));
            time->set_text(buf);
            return true;
        }, 50);
    });
    d.signal_response().connect([this, finish](int) {
        finish();
        vo_dialog_->hide();
    });
    d.signal_hide().connect([this, finish] { finish(); });
    d.show_all();
}

void MainWindow::cmd_copy(bool cut) {
    const auto ids = editor_.selection();
    if (ids.empty()) {
        hint("Select one or more clips to copy");
        return;
    }
    editor_.clipboard = editor_.project.copy_clips(ids, timeline_->linked);
    const std::size_t n = editor_.clipboard.items.size();
    if (!cut) {
        hint("Copied " + count_of(std::size_t(n), "clip", "clips") + ". Ctrl+V pastes them at the playhead.");
        update_actions();
        return;
    }
    const bool linked = timeline_->linked;
    int removed = 0;
    editor_.edit("Cut", [&](Project &p) {
        removed = p.remove_many(ids, linked, false);
        return removed > 0;
    });
    hint("Cut " + count_of(std::size_t(n), "clip", "clips") + ". Ctrl+V pastes them at the playhead.");
    update_actions();
}

void MainWindow::cmd_paste() {
    if (editor_.clipboard.empty()) {
        hint("Nothing to paste. Copy a clip first (Ctrl+C).");
        return;
    }
    const Micros at = editor_.project.frame_floor(editor_.playhead());
    std::vector<int> made;
    const ClipBundle b = editor_.clipboard;
    editor_.edit("Paste", [&](Project &p) {
        made = p.paste(b, at);
        return !made.empty();
    });
    if (made.empty()) {
        hint("No room to paste there: every track of that kind is busy and no more tracks can be added.");
        return;
    }
    editor_.select_set(made);
    hint("Pasted " + count_of(made.size(), "clip", "clips") + " at " + format_time(at, editor_.project.fps()));
}

void MainWindow::cmd_duplicate() {
    const auto ids = editor_.selection();
    if (ids.empty()) {
        hint("Select one or more clips to duplicate");
        return;
    }
    const ClipBundle b = editor_.project.copy_clips(ids, timeline_->linked);
    std::vector<int> made;
    editor_.edit("Duplicate", [&](Project &p) {
        made = p.paste(b, b.end);
        return !made.empty();
    });
    if (made.empty()) {
        hint("No room for a copy right after the selection");
        return;
    }
    editor_.select_set(made);
    hint("Duplicated " + count_of(made.size(), "clip", "clips"));
}

void MainWindow::offer_relink(const std::vector<std::string> &first) {
    std::vector<std::string> missing = first;
    while (!missing.empty()) {
        std::string list;
        for (std::size_t i = 0; i < missing.size() && i < 8; ++i)
            list += Glib::path_get_basename(missing[i]) + "   (" + Glib::path_get_dirname(missing[i]) + ")\n";
        if (missing.size() > 8)
            list += "\u2026and " + std::to_string(missing.size() - 8) + " more\n";
        Gtk::MessageDialog d(*this,
                             missing.size() == 1 ? std::string("1 media file is missing")
                                                 : std::to_string(missing.size()) + " media files are missing",
                             false,
                             Gtk::MESSAGE_WARNING, Gtk::BUTTONS_NONE, true);
        d.set_secondary_text(list + "\nLocate the first one and the others in the same folder are found too. "
                             "Until then the clips stay on the timeline and show as offline.");
        d.add_button("_Later", Gtk::RESPONSE_CANCEL);
        d.add_button("_Locate\u2026", Gtk::RESPONSE_ACCEPT)->get_style_context()->add_class("suggested-action");
        d.set_default_response(Gtk::RESPONSE_ACCEPT);
        const int r = d.run();
        d.hide();
        if (r != Gtk::RESPONSE_ACCEPT || !locate_media(missing.front()))
            return;
        missing = editor_.project.missing_media();
    }
    hint("All media found");
}

bool MainWindow::locate_media(const std::string &from) {
    const std::string name = Glib::path_get_basename(from);
    Gtk::FileChooserDialog d(*this, "Locate \u201c" + name + "\u201d", Gtk::FILE_CHOOSER_ACTION_OPEN);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Use This File", Gtk::RESPONSE_ACCEPT);
    std::string start = Glib::path_get_dirname(from);
    if (!Glib::file_test(start, Glib::FILE_TEST_IS_DIR))
        start = editor_.path().empty() ? Glib::get_home_dir() : Glib::path_get_dirname(editor_.path());
    d.set_current_folder(start);
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return false;
    const std::string chosen = d.get_filename();
    d.hide();
    MediaItem item;
    std::string error;
    if (!probe_media(chosen, item, &error)) {
        message(*this, "Can't use \u201c" + Glib::path_get_basename(chosen) + "\u201d", error);
        return false;
    }
    // The same folder probably holds the other missing files too.
    std::vector<std::pair<std::string, MediaItem>> found = {{from, item}};
    const std::string folder = Glib::path_get_dirname(chosen);
    for (const auto &m : editor_.project.missing_media()) {
        if (m == from)
            continue;
        const std::string cand = Glib::build_filename(folder, Glib::path_get_basename(m));
        MediaItem mi;
        if (Glib::file_test(cand, Glib::FILE_TEST_EXISTS) && probe_media(cand, mi, nullptr))
            found.push_back({m, mi});
    }
    std::string shorter;
    editor_.edit(found.size() > 1 ? "Relink media files" : "Relink media", [&](Project &p) {
        for (const auto &[old_path, mi] : found) {
            for (const auto &t : p.tracks)
                for (const auto &c : t.clips)
                    if (c.path == old_path && c.kind == ClipKind::Media && mi.duration > 0 &&
                        c.out > mi.duration + p.frame_time(1))
                        shorter = mi.name;
            p.relink(old_path, mi);
        }
        return true;
    });
    for (const auto &f : found)
        editor_.analyzer.add(f.second);
    std::string msg = "Relinked \u201c" + name + "\u201d";
    if (found.size() > 1)
        msg += " and found " + std::to_string(found.size() - 1) + " more in the same folder";
    if (!shorter.empty())
        msg += ". Note: \u201c" + shorter + "\u201d is shorter than before; clips past its end hold the last frame.";
    hint(msg);
    return true;
}

void MainWindow::cmd_remove_media(const std::string &path) {
    if (editor_.project.media_used(path)) {
        hint("That file is used on the timeline. Delete its clips first, then remove it from the project.");
        return;
    }
    const MediaItem *m = editor_.project.media_item(path);
    const std::string name = m ? m->name : Glib::path_get_basename(path);
    if (editor_.edit("Remove from project", [&](Project &p) { return p.remove_media(path); }))
        hint("Removed \u201c" + name + "\u201d from the project (the file itself is untouched)");
}

void MainWindow::cmd_select_all() {
    std::vector<int> ids;
    for (const auto &t : editor_.project.tracks)
        for (const auto &c : t.clips)
            ids.push_back(c.id);
    editor_.select_set(ids);
    hint(count_of(ids.size(), "clip", "clips") + " selected");
}

void MainWindow::cmd_delete(bool ripple) {
    if (timeline_ && timeline_->has_key_selection()) {
        cmd_delete_key();
        return;
    }
    if (editor_.selection().size() > 1) {
        const auto ids = editor_.selection();
        const bool linked = timeline_->linked;
        const bool rip = ripple || timeline_->ripple;
        int n = 0;
        editor_.edit(rip ? "Ripple delete clips" : "Delete clips", [&](Project &p) {
            n = p.remove_many(ids, linked, rip);
            return n > 0;
        });
        hint("Deleted " + count_of(std::size_t(n), "clip", "clips"));
        return;
    }
    const int id = editor_.selected();
    if (!editor_.project.editable(id))
        return;
    const bool linked = timeline_->linked;
    const bool rip = ripple || timeline_->ripple;
    bool rippled = false;
    if (editor_.edit(rip ? "Ripple delete" : "Delete", [&](Project &p) { return p.remove(id, linked, rip, &rippled); })) {
        if (rip && !rippled)
            hint("Deleted. The gap could not close because a clip on another track would overlap.");
    }
}

void MainWindow::cmd_toggle_link() {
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
        p.unlink(id);
        return true;
    });
}

void MainWindow::cmd_detach_audio() {
    const int id = editor_.selected();
    editor_.edit("Detach audio", [id](Project &p) { return p.editable(id) && p.detach_audio(id) != 0; });
}

void MainWindow::cmd_crossfade(bool on) {
    const int id = editor_.selected();
    if (!editor_.project.clip(id)) {
        hint("Select the second of two touching clips to crossfade between them");
        return;
    }
    const Micros len = on ? kSecond : 0;
    if (!editor_.edit(on ? "Crossfade" : "Remove transition",
                      [=](Project &p) { return p.editable(id) && p.set_transition(id, len) >= 0; }))
        hint("A crossfade needs a clip right before this one on the same track");
}

void MainWindow::cmd_transition(TransitionType type, int clip) {
    const int id = clip ? clip : editor_.selected();
    if (!editor_.project.clip(id) || !editor_.project.previous_adjacent(id)) {
        hint("Select the second of two touching clips, or drop the transition on the cut between them");
        return;
    }
    const bool ok = editor_.edit(std::string(transition_name(type)), [=](Project &p) {
        Clip *c = p.clip(id);
        if (!c || !p.editable(id))
            return false;
        if (c->transition <= 0 && p.set_transition(id, kSecond) < 0)
            return false;
        c->transition_type = type;
        p.touch();
        return true;
    });
    if (ok) {
        editor_.select(id);
        hint(std::string(transition_name(type)) + " into \u201c" + editor_.project.clip(id)->name + "\u201d");
    } else {
        hint("A transition needs a clip right before this one on the same track");
    }
}

void MainWindow::cmd_add_text(const std::string &preset) {
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    int new_id = 0;
    editor_.edit("Add text", [&](Project &p) {
        Clip c = ui::title_preset(preset, p, t);
        int track = 0;
        for (const auto &tr : p.tracks)
            if (tr.kind == TrackKind::Overlay && !tr.locked && !tr.captions && p.is_free(tr.id, c.start, c.duration())) {
                track = tr.id;
                break;
            }
        if (!track) {
            if (p.count_tracks(TrackKind::Overlay) >= Project::kMaxOverlayTracks)
                return false;
            track = p.add_track(TrackKind::Overlay, p.count_tracks(TrackKind::Overlay) ? "Titles " +
                                    std::to_string(p.count_tracks(TrackKind::Overlay) + 1) : "Titles");
        }
        new_id = p.add_clip(track, c);
        return new_id != 0;
    });
    if (new_id) {
        editor_.select(new_id);
        inspector_->show_text_tab();
    } else {
        hint("No room for a title at the playhead");
    }
}

void MainWindow::set_tool(TimelineView::Tool t) {
    timeline_->set_tool(t);
    tool_select_->set_active(t == TimelineView::Tool::Select);
    tool_razor_->set_active(t == TimelineView::Tool::Razor);
    tool_trim_->set_active(t == TimelineView::Tool::Trim);
}

void MainWindow::open_trim_entry(const std::string &start) {
    const std::string what = timeline_->trim_target_name();
    trim_what_.set_text(what.empty() ? "Select a clip first" : what);
    trim_entry_.set_text(start);
    trim_pop_.popup();
    trim_entry_.grab_focus();
    trim_entry_.set_position(-1);
}

// FW9: line up a separate sound recording with the selected video clip
// from the waveforms, put it under the clip and link the two. An unlinked
// sound clip selected with it is used (moved into place); otherwise pick a
// sound file from the bin or the disk.
void MainWindow::cmd_sync_sound() {
    if (simple_mode_) {
        hint("Sync sound is in Advanced mode");
        return;
    }
    const Project &p0 = editor_.project;
    const int vid = editor_.selected();
    const Clip *v = p0.clip(vid);
    if (!v || v->kind != ClipKind::Media || !p0.track_of(vid)->picture()) {
        hint("Select a video clip to sync sound to");
        return;
    }
    if (v->speed != 1.0 || v->hold > 0) {
        hint("Sync works on clips at normal speed");
        return;
    }
    const std::string cam_path = v->path;
    const Micros cam_in = v->in, cam_out = v->out;
    int audio_id = 0;
    std::string rec_path;
    for (int id : editor_.selection()) {
        const Clip *a = p0.clip(id);
        if (a && id != vid && a->link != vid && p0.track_of(id)->kind == TrackKind::Audio && a->kind == ClipKind::Media) {
            audio_id = id;
            rec_path = a->path;
            break;
        }
    }
    if (rec_path.empty()) {
        Gtk::Dialog d("Sync Sound", *this, true);
        d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
        d.add_button("_Sync", Gtk::RESPONSE_OK);
        d.set_default_response(Gtk::RESPONSE_OK);
        auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
        box->set_border_width(14);
        auto *intro = Gtk::manage(new Gtk::Label(
            "Pick the sound recorder's file for \u201c" + v->name +
            "\u201d. It is lined up from the sound both recorded and goes under the clip, linked to it. "
            "The camera's own sound stays, muted."));
        intro->set_line_wrap(true);
        intro->set_max_width_chars(52);
        intro->set_xalign(0);
        box->pack_start(*intro, Gtk::PACK_SHRINK);
        Gtk::ComboBoxText bin;
        for (const auto &m : p0.media)
            if (m.has_audio && m.path != cam_path)
                bin.append(m.path, m.name);
        Gtk::FileChooserButton file("Choose a sound file", Gtk::FILE_CHOOSER_ACTION_OPEN);
        auto filt = Gtk::FileFilter::create();
        filt->set_name("Sound and video");
        filt->add_mime_type("audio/*");
        filt->add_mime_type("video/*");
        file.add_filter(filt);
        auto *g = Gtk::manage(new Gtk::Grid());
        g->set_row_spacing(8);
        g->set_column_spacing(10);
        auto *l1 = Gtk::manage(new Gtk::Label("From the bin"));
        auto *l2 = Gtk::manage(new Gtk::Label("Or a file"));
        l1->set_xalign(0);
        l2->set_xalign(0);
        g->attach(*l1, 0, 0);
        g->attach(bin, 1, 0);
        g->attach(*l2, 0, 1);
        g->attach(file, 1, 1);
        bin.set_hexpand(true);
        // Prefer a sound-only file (a recorder's) when there is one.
        for (const auto &m : p0.media)
            if (m.type == MediaType::Audio && m.path != cam_path) {
                bin.set_active_id(m.path);
                break;
            }
        file.signal_file_set().connect([&] { bin.unset_active(); });
        bin.signal_changed().connect([&] {
            if (bin.get_active_row_number() >= 0)
                file.unselect_all();
        });
        box->pack_start(*g, Gtk::PACK_SHRINK);
        d.get_content_area()->pack_start(*box, Gtk::PACK_EXPAND_WIDGET);
        d.show_all();
        if (d.run() != Gtk::RESPONSE_OK)
            return;
        rec_path = !file.get_filename().empty() ? file.get_filename() : std::string(bin.get_active_id());
        if (rec_path.empty()) {
            hint("No sound file picked");
            return;
        }
    }
    MediaItem rm;
    if (const MediaItem *m = p0.media_item(rec_path)) {
        rm = *m;
    } else {
        std::string err;
        if (!probe_media(rec_path, rm, &err)) {
            message(*this, "Can't use that file", err);
            return;
        }
    }

    // Find the offset on a thread, with a progress dialog.
    Gtk::Dialog d("Syncing sound", *this, true);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    box->set_border_width(14);
    auto *lab = Gtk::manage(new Gtk::Label("Listening to \u201c" + rm.name + "\u201d\u2026"));
    lab->set_xalign(0);
    Gtk::ProgressBar bar;
    bar.set_size_request(360, -1);
    box->pack_start(*lab, Gtk::PACK_SHRINK);
    box->pack_start(bar, Gtk::PACK_SHRINK);
    d.get_content_area()->pack_start(*box, Gtk::PACK_EXPAND_WIDGET);
    std::atomic<double> prog{0};
    std::atomic<bool> stop{false}, done{false};
    SyncResult res;
    std::thread job([&] {
        res = find_sync(cam_path, cam_in, cam_out, rec_path, [&](double x) { prog = x; }, &stop);
        done = true;
    });
    auto conn = Glib::signal_timeout().connect(
        [&] {
            bar.set_fraction(prog.load());
            if (done.load())
                d.response(Gtk::RESPONSE_OK);
            return true;
        },
        100);
    d.show_all();
    const int resp = d.run();
    if (!alive_ || !*alive_) {
        stop = true;
        job.join();
        conn.disconnect();
        return;
    }
    if (resp != Gtk::RESPONSE_OK)
        stop = true;
    job.join();
    conn.disconnect();
    d.hide();
    if (resp != Gtk::RESPONSE_OK || stop.load())
        return;
    if (!res.ok) {
        message(*this, "Couldn't sync the sound", res.error);
        return;
    }
    std::string err;
    int aid = 0;
    const bool ok = editor_.edit("Sync sound", [&](Project &p) {
        aid = apply_sync(p, vid, rm, res.offset, audio_id, &err);
        return aid != 0;
    });
    if (!ok || !aid) {
        message(*this, "Couldn't place the synced sound", err);
        return;
    }
    if (!p0.media_item(rec_path) && editor_.project.media_item(rec_path))
        editor_.analyzer.add(rm);
    char buf[160];
    std::snprintf(buf, sizeof buf, "Sound synced: the recording is %s%.3f s from the clip (match %.1f\u00d7)",
                  res.offset >= 0 ? "+" : "\u2212", std::fabs(double(res.offset) / kSecond), res.confidence);
    hint(buf);
    editor_.select(vid);
}

void MainWindow::cmd_add_adjustment() {
    if (simple_mode_) {
        hint("Adjustment layers are in Advanced mode");
        return;
    }
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    int new_id = 0;
    editor_.edit("Add adjustment layer", [&](Project &p) {
        Clip c;
        c.kind = ClipKind::Adjust;
        c.name = "Adjustment layer";
        c.start = t;
        c.in = 0;
        c.out = 5 * kSecond;
        // Over the selected clip by default: same start and length.
        if (const Clip *sel = p.clip(editor_.selected()); sel && p.track_of(sel->id)->picture()) {
            c.start = sel->start;
            c.out = sel->duration();
        }
        // An overlay track holding only adjustment layers, else a new one
        // just above the video tracks: titles and logos above it stay as
        // they are.
        int track = 0;
        for (const auto &tr : p.tracks) {
            const bool only_adjust = std::all_of(tr.clips.begin(), tr.clips.end(),
                                                 [](const Clip &x) { return x.kind == ClipKind::Adjust; });
            if (tr.kind == TrackKind::Overlay && !tr.locked && !tr.captions && only_adjust &&
                p.is_free(tr.id, c.start, c.duration())) {
                track = tr.id;
                break;
            }
        }
        if (!track) {
            if (p.count_tracks(TrackKind::Overlay) >= Project::kMaxOverlayTracks)
                return false;
            track = p.add_track(TrackKind::Overlay, "Adjustments");
            Track tr = *p.track(track);
            p.tracks.pop_back();
            std::size_t pos = 0;
            for (std::size_t i = 0; i < p.tracks.size(); ++i)
                if (p.tracks[i].kind == TrackKind::Video)
                    pos = i + 1;
            p.tracks.insert(p.tracks.begin() + std::ptrdiff_t(pos), tr);
        }
        new_id = p.add_clip(track, c);
        return new_id != 0;
    });
    if (new_id) {
        editor_.select(new_id);
        inspector_->show_colour_tab();
    } else {
        hint("No room for an adjustment layer here");
    }
}

void MainWindow::cmd_add_track(TrackKind kind) {
    editor_.edit("Add track", [kind](Project &p) {
        const int max = kind == TrackKind::Audio ? Project::kMaxAudioTracks
                        : kind == TrackKind::Overlay ? Project::kMaxOverlayTracks : Project::kMaxVideoTracks;
        const int n = p.count_tracks(kind);
        if (n >= max)
            return false;
        const std::string base = kind == TrackKind::Audio ? "Audio " : kind == TrackKind::Overlay ? "Titles " : "Video ";
        const int id = p.add_track(kind, base + std::to_string(n + 1));
        if (kind == TrackKind::Video) {
            // Video tracks sit under the overlay tracks.
            Track tr = *p.track(id);
            p.tracks.pop_back();
            std::size_t pos = 0;
            for (std::size_t i = 0; i < p.tracks.size(); ++i)
                if (p.tracks[i].kind == TrackKind::Video)
                    pos = i + 1;
            p.tracks.insert(p.tracks.begin() + std::ptrdiff_t(pos), tr);
        }
        return true;
    });
}

void MainWindow::cmd_remove_empty_tracks() {
    int removed = 0;
    editor_.edit("Remove empty tracks", [&](Project &p) {
        std::vector<int> ids;
        for (const auto &t : p.tracks)
            if (t.clips.empty())
                ids.push_back(t.id);
        // Keep one track of each kind.
        for (int id : ids) {
            const Track *t = p.track(id);
            if (p.count_tracks(t->kind) > 1 && p.remove_track(id))
                ++removed;
        }
        return removed > 0;
    });
    hint(removed ? "Removed " + count_of(std::size_t(removed), "empty track", "empty tracks") : "No empty tracks to remove");
}

void MainWindow::cmd_marker() {
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    const Micros tol = editor_.project.frame_time(1);
    editor_.edit("Marker", [&](Project &p) {
        if (p.remove_marker_near(t, tol / 2 + 1))
            return true;
        p.add_marker(t, "Marker " + std::to_string(p.markers.size() + 1));
        return true;
    });
}

void MainWindow::cmd_set_in(bool in) {
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    editor_.edit(in ? "Set In" : "Set Out", [&](Project &p) {
        if (in) {
            p.in_point = t;
            if (p.out_point >= 0 && p.out_point <= t)
                p.out_point = -1;
        } else {
            p.out_point = t;
            if (p.in_point >= t)
                p.in_point = -1;
        }
        return true;
    });
}

void MainWindow::cmd_nudge(int frames) {
    // Alt+Left/Right moves the selected clip by frames.
    const auto ids = editor_.selection();
    const Micros d = editor_.project.frame_time(std::abs(frames)) * (frames < 0 ? -1 : 1);
    const bool linked = timeline_->linked;
    editor_.edit("Nudge", [=](Project &p) { return p.move_many(ids, d, linked); }, "nudge");
}

void MainWindow::cmd_fullscreen() {
    static bool on = false;
    on = !on;
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&menubar_, &toolbar_, bin_.get(), inspector_.get(),
                                                               &timeline_box_, &status_})
        w->set_visible(!on);
    if (on) {
        fullscreen();
        fullscreen_ = std::make_unique<Gtk::Window>();  // marker only: we are fullscreen
    } else {
        unfullscreen();
        fullscreen_.reset();
    }
}

void MainWindow::clip_menu(int clip, GdkEventButton *e) {
    if (!editor_.is_selected(clip))
        editor_.select(clip);
    for (auto *w : context_menu_.get_children())
        context_menu_.remove(*w);
    item(context_menu_, "Cu_t", "cut", "<Primary>x");
    item(context_menu_, "_Copy", "copy", "<Primary>c");
    item(context_menu_, "_Paste at Playhead", "paste", "<Primary>v");
    item(context_menu_, "D_uplicate", "duplicate", "<Primary>d");
    sep(context_menu_);
    item(context_menu_, "_Split at Playhead", "split", "s");
    item(context_menu_, "_Delete", "delete", "Delete");
    item(context_menu_, "Ripple Dele_te", "ripple-delete", "<Shift>Delete");
    sep(context_menu_);
    {
        auto *sp = Gtk::manage(new Gtk::MenuItem("Spee_d", true));
        auto *sm = Gtk::manage(new Gtk::Menu());
        sp->set_submenu(*sm);
        item(*sm, "25 % (Slow motion)", "speed-25");
        item(*sm, "50 %", "speed-50");
        item(*sm, "75 %", "speed-75");
        item(*sm, "_Normal (100 %)", "speed-100");
        item(*sm, "150 %", "speed-150");
        item(*sm, "200 % (Fast)", "speed-200");
        item(*sm, "400 %", "speed-400");
        context_menu_.append(*sp);
    }
    item(context_menu_, "_Freeze Frame", "freeze", "f");
    sep(context_menu_);
    item(context_menu_, "_Link / Unlink Audio", "toggle-link", "<Primary>l");
    item(context_menu_, "Detach _Audio", "detach-audio");
    // Same wording as the Clip menu: five transition types, one Remove.
    auto *trans = Gtk::manage(new Gtk::MenuItem("_Transition In", true));
    auto *tm = Gtk::manage(new Gtk::Menu());
    trans->set_submenu(*tm);
    item(*tm, "_Crossfade", "crossfade");
    item(*tm, "Dip to _Black", "dip-black");
    item(*tm, "Dip to _White", "dip-white");
    item(*tm, "_Wipe", "wipe");
    item(*tm, "_Slide", "slide");
    context_menu_.append(*trans);
    item(context_menu_, "_Remove Transition", "no-crossfade");
    sep(context_menu_);
    auto *fx = Gtk::manage(new Gtk::MenuItem("_Effects", true));
    fx->set_submenu(*effects_menu());
    context_menu_.append(*fx);
    if (const Clip *cc = editor_.project.clip(clip); cc && !cc->path.empty() &&
                                                    !Glib::file_test(cc->path, Glib::FILE_TEST_EXISTS)) {
        auto *loc = Gtk::manage(new Gtk::MenuItem("_Locate Missing Media\u2026", true));
        const std::string path = cc->path;
        loc->signal_activate().connect([this, path] {
            if (locate_media(path)) {
                const auto rest = editor_.project.missing_media();
                if (!rest.empty())
                    offer_relink(rest);
            }
        });
        context_menu_.append(*loc);
    }
    auto *props = Gtk::manage(new Gtk::MenuItem("_Properties", true));
    props->signal_activate().connect([this, clip] {
        const Clip *c = editor_.project.clip(clip);
        if (c && c->kind == ClipKind::Text)
            inspector_->show_text_tab();
        else
            inspector_->show_clip_tab();
    });
    context_menu_.append(*props);
    sep(context_menu_);
    item(context_menu_, "Add _Keyframe at Playhead", "add-key");
    {
        auto *here = Gtk::manage(new Gtk::MenuItem("Add Keyframe _Here", true));
        const Micros at = timeline_->pointer_time();
        here->signal_activate().connect([this, clip, at] { timeline_->add_key_at(clip, at); });
        context_menu_.append(*here);
    }
    item(context_menu_, "_Previous Keyframe", "prev-key", "bracketleft");
    item(context_menu_, "_Next Keyframe", "next-key", "bracketright");
    context_menu_.show_all();
    if (!context_menu_.get_attach_widget())
        context_menu_.attach_to_widget(*this);
    context_menu_.popup_at_pointer(reinterpret_cast<GdkEvent *>(e));
}

void MainWindow::key_menu(int clip, Micros t, GdkEventButton *e) {
    key_menu_clip_ = clip;
    key_menu_time_ = t;
    gap_track_ = 0;
    for (auto *w : context_menu_.get_children())
        context_menu_.remove(*w);
    item(context_menu_, "Delete Key_frame", "delete-key", "Delete");
    item(context_menu_, "_Previous Keyframe", "prev-key", "bracketleft");
    item(context_menu_, "_Next Keyframe", "next-key", "bracketright");
    sep(context_menu_);
    item(context_menu_, "Add _Keyframe at Playhead", "add-key");
    context_menu_.show_all();
    if (!context_menu_.get_attach_widget())
        context_menu_.attach_to_widget(*this);
    context_menu_.popup_at_pointer(reinterpret_cast<GdkEvent *>(e));
}

void MainWindow::gap_menu(int track, Micros at, GdkEventButton *e) {
    gap_track_ = track;
    gap_at_ = at;
    update_actions();
    for (auto *w : context_menu_.get_children())
        context_menu_.remove(*w);
    item(context_menu_, "_Close this Gap", "close-gap");
    context_menu_.show_all();
    if (!context_menu_.get_attach_widget())
        context_menu_.attach_to_widget(*this);
    context_menu_.popup_at_pointer(reinterpret_cast<GdkEvent *>(e));
}

void MainWindow::cmd_close_gap(int track, Micros at) {
    if (!track)
        return;
    const bool linked = timeline_->linked;
    if (editor_.edit("Close gap", [&](Project &p) { return p.close_gap(track, at, linked); }))
        hint("Gap closed");
    else
        hint("That gap could not close");
    gap_track_ = 0;
}

void MainWindow::cmd_prev_key() {
    if (!timeline_->jump_key(-1))
        hint("No previous keyframe on this clip");
}

void MainWindow::cmd_next_key() {
    if (!timeline_->jump_key(1))
        hint("No next keyframe on this clip");
}

void MainWindow::cmd_add_key() {
    if (!timeline_->add_key_at_playhead())
        hint("Select a clip to add a keyframe");
}

void MainWindow::cmd_delete_key() {
    if (!timeline_->delete_selected_key())
        hint("No keyframe selected");
}

bool MainWindow::on_key_press_event(GdkEventKey *e) {
    const guint mods = e->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK);
    // Esc during a drag puts everything back as it was before the drag.
    // Otherwise Esc is Select None (below).
    if (!mods && e->keyval == GDK_KEY_Escape && editor_.dragging()) {
        timeline_->cancel_drag();
        preview_->cancel_drag();
        editor_.cancel_drag();
        hint("Drag cancelled");
        return true;
    }
    // Typing in a text field gets every key that has no Ctrl.
    if (is_text_widget(get_focus()) && !(mods & GDK_CONTROL_MASK))
        return Gtk::ApplicationWindow::on_key_press_event(e);
    // Clip clipboard keys, unless a text field has the focus (it keeps its
    // own copy and paste).
    if (mods == GDK_CONTROL_MASK && !is_text_widget(get_focus()) && !palette_.get_visible()) {
        switch (gdk_keyval_to_lower(e->keyval)) {
        case GDK_KEY_c: cmd_copy(false); return true;
        case GDK_KEY_x: cmd_copy(true); return true;
        case GDK_KEY_v: cmd_paste(); return true;
        case GDK_KEY_d: cmd_duplicate(); return true;
        case GDK_KEY_a: cmd_select_all(); return true;
        default: break;
        }
    }
    if (palette_.get_visible()) {
        if (e->keyval == GDK_KEY_Escape) {
            hide_overlays();
            return true;
        }
        return Gtk::ApplicationWindow::on_key_press_event(e);
    }
    if (e->keyval == GDK_KEY_Escape && (shortcuts_.get_visible() || tour_.get_visible())) {
        hide_overlays();
        return true;
    }
    if (fullscreen_ && e->keyval == GDK_KEY_Escape) {
        cmd_fullscreen();
        return true;
    }
    if (!(mods & GDK_CONTROL_MASK) && e->keyval == GDK_KEY_question) {
        show_shortcuts(!shortcuts_.get_visible());
        return true;
    }
    // Tab is GTK's focus navigation; Focus Mode is Ctrl+Shift+F (review-1 B5).
    // FW6: the source monitor's own keys while it has the focus.
    if (source_ && source_->get_visible()) {
        Gtk::Widget *f = get_focus();
        if (f && (f == source_.get() || f->is_ancestor(*source_)) && source_->handle_key(e))
            return true;
    }
    if (!(mods & GDK_CONTROL_MASK)) {
        const bool shift = mods & GDK_SHIFT_MASK, alt = mods & GDK_MOD1_MASK;
        const Micros dur = editor_.project.duration();
        switch (e->keyval) {
        case GDK_KEY_comma: if (!alt) { cmd_source_edit(false); return true; } break;
        case GDK_KEY_period: if (!alt) { cmd_source_edit(true); return true; } break;
        case GDK_KEY_space: preview_->toggle_play(); return true;
        case GDK_KEY_j: case GDK_KEY_J: preview_->shuttle(-1); return true;
        case GDK_KEY_k: case GDK_KEY_K: preview_->shuttle(0); return true;
        case GDK_KEY_l: case GDK_KEY_L: preview_->shuttle(1); return true;
        case GDK_KEY_Left:
            if (!alt && preview_->picture_focused() && preview_->nudge(shift ? -10 : -1, 0)) return true;
            if (alt) cmd_nudge(shift ? -10 : -1); else preview_->step(shift ? -10 : -1);
            return true;
        case GDK_KEY_Right:
            if (!alt && preview_->picture_focused() && preview_->nudge(shift ? 10 : 1, 0)) return true;
            if (alt) cmd_nudge(shift ? 10 : 1); else preview_->step(shift ? 10 : 1);
            return true;
        case GDK_KEY_Home: preview_->seek(0); return true;
        case GDK_KEY_End: preview_->seek(dur); return true;
        case GDK_KEY_Up: case GDK_KEY_Down: {
            if (preview_->picture_focused() &&
                preview_->nudge(0, (e->keyval == GDK_KEY_Up ? -1 : 1) * (shift ? 10 : 1)))
                return true;
            // Previous / next edit point.
            const Micros now = editor_.playhead();
            auto pts = editor_.project.snap_points({});
            pts.push_back(0);
            pts.push_back(dur);
            std::sort(pts.begin(), pts.end());
            Micros target = e->keyval == GDK_KEY_Up ? 0 : dur;
            if (e->keyval == GDK_KEY_Up) {
                for (Micros p : pts) if (p < now - 1000) target = p;
            } else {
                for (auto it = pts.rbegin(); it != pts.rend(); ++it) if (*it > now + 1000) target = *it;
            }
            preview_->seek(target);
            return true;
        }
        case GDK_KEY_s: case GDK_KEY_S: if (!alt) { cmd_split(); return true; } break;
        case GDK_KEY_f: case GDK_KEY_F:
            if (!alt && !shift) { cmd_freeze(); return true; }
            if (!alt && shift) { cmd_match_frame(); return true; }
            break;
        case GDK_KEY_Delete: case GDK_KEY_BackSpace: cmd_delete(shift); return true;
        case GDK_KEY_bracketleft: cmd_prev_key(); return true;
        case GDK_KEY_bracketright: cmd_next_key(); return true;
        case GDK_KEY_i: case GDK_KEY_I: cmd_set_in(true); return true;
        case GDK_KEY_o: case GDK_KEY_O: cmd_set_in(false); return true;
        case GDK_KEY_m: case GDK_KEY_M: cmd_marker(); return true;
        case GDK_KEY_t: case GDK_KEY_T: cmd_add_text("Lower third"); return true;
        case GDK_KEY_n: case GDK_KEY_N: snap_->set_active(!snap_->get_active()); return true;
        case GDK_KEY_v: case GDK_KEY_V: tool_select_->set_active(true); return true;
        case GDK_KEY_r: case GDK_KEY_R: tool_trim_->set_active(true); return true;
        case GDK_KEY_c: case GDK_KEY_C:
            if (shift)
                cmd_caption_add();
            else
                tool_razor_->set_active(true);
            return true;
        case GDK_KEY_equal: case GDK_KEY_plus: case GDK_KEY_KP_Add:
            if (timeline_->tool() == TimelineView::Tool::Trim && e->keyval != GDK_KEY_equal) {
                open_trim_entry("+");
                return true;
            }
            timeline_->set_zoom(timeline_->zoom() * 1.5);
            return true;
        case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
            if (timeline_->tool() == TimelineView::Tool::Trim) {
                open_trim_entry("-");
                return true;
            }
            timeline_->set_zoom(timeline_->zoom() / 1.5);
            return true;
        case GDK_KEY_backslash: timeline_->zoom_to_fit(); return true;
        case GDK_KEY_Escape: editor_.select(0); return true;
        case GDK_KEY_F11: cmd_fullscreen(); return true;
        default: break;
        }
    }
    return Gtk::ApplicationWindow::on_key_press_event(e);
}

void MainWindow::cmd_shortcuts() { show_shortcuts(!shortcuts_.get_visible()); }

// ---------------------------------------------------------------- overlays

namespace {
Gtk::Box *kbd_row(const std::string &keys, const std::string &what) {
    auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    auto *kb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 3));
    kb->set_size_request(130, -1);
    std::string k = keys;
    std::size_t pos = 0;
    while (pos <= k.size()) {
        const std::size_t sp = k.find(' ', pos);
        const std::string part = k.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos);
        if (!part.empty()) {
            auto *l = Gtk::manage(new Gtk::Label(part));
            l->get_style_context()->add_class("kbd");
            kb->pack_start(*l, Gtk::PACK_SHRINK);
        }
        if (sp == std::string::npos)
            break;
        pos = sp + 1;
    }
    row->pack_start(*kb, Gtk::PACK_SHRINK);
    auto *l = Gtk::manage(new Gtk::Label(what));
    l->set_xalign(0);
    row->pack_start(*l, Gtk::PACK_EXPAND_WIDGET);
    return row;
}
}  // namespace

void MainWindow::build_overlays() {
    // Command search (Ctrl+K): every menu command by name.
    palette_.get_style_context()->add_class("overlay-card");
    palette_.set_halign(Gtk::ALIGN_CENTER);
    palette_.set_valign(Gtk::ALIGN_START);
    palette_.set_margin_top(70);
    palette_.set_size_request(520, -1);
    palette_entry_.set_placeholder_text("Type a command: split, crossfade, export\u2026");
    palette_.pack_start(palette_entry_, Gtk::PACK_SHRINK);
    auto *ps = Gtk::manage(new Gtk::ScrolledWindow());
    ps->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    ps->set_min_content_height(300);
    ps->set_max_content_height(300);
    ps->add(palette_list_);
    palette_list_.set_selection_mode(Gtk::SELECTION_BROWSE);
    palette_.pack_start(*ps, Gtk::PACK_EXPAND_WIDGET);
    palette_.pack_start(*dim_text("\u2191\u2193 to pick, Enter to run, Esc to close"), Gtk::PACK_SHRINK);
    palette_entry_.signal_search_changed().connect([this] { filter_palette(); });
    palette_entry_.signal_activate().connect([this] {
        if (auto *row = palette_list_.get_selected_row())
            row->activate();
    });
    palette_entry_.signal_key_press_event().connect(
        [this](GdkEventKey *e) {
            if (e->keyval == GDK_KEY_Escape) {
                hide_overlays();
                return true;
            }
            if (e->keyval != GDK_KEY_Down && e->keyval != GDK_KEY_Up)
                return false;
            auto *row = palette_list_.get_selected_row();
            int i = row ? row->get_index() : -1;
            for (int tries = 0; tries < 200; ++tries) {
                i += e->keyval == GDK_KEY_Down ? 1 : -1;
                auto *r = palette_list_.get_row_at_index(i);
                if (!r)
                    break;
                if (r->get_child_visible() && r->get_visible()) {
                    palette_list_.select_row(*r);
                    break;
                }
            }
            return true;
        },
        false);
    palette_list_.signal_row_activated().connect([this](Gtk::ListBoxRow *row) {
        const int i = std::atoi(row->get_name().c_str());
        hide_overlays();
        if (i >= 0 && i < int(commands_.size()) && commands_[i].item && commands_[i].item->get_sensitive())
            commands_[i].item->activate();
        else
            hint("That command isn't available right now");
    });
    window_overlay_.add_overlay(palette_);

    // Shortcuts (?).
    shortcuts_.get_style_context()->add_class("overlay-card");
    shortcuts_.set_halign(Gtk::ALIGN_CENTER);
    shortcuts_.set_valign(Gtk::ALIGN_CENTER);
    auto *sh = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    auto *sht = Gtk::manage(new Gtk::Label("Keyboard shortcuts"));
    sht->get_style_context()->add_class("h1");
    sht->set_xalign(0);
    sh->pack_start(*sht, Gtk::PACK_EXPAND_WIDGET);
    auto *shx = glyph::button("x", "Close (Esc)");
    shx->signal_clicked().connect([this] { hide_overlays(); });
    sh->pack_end(*shx, Gtk::PACK_SHRINK);
    shortcuts_.pack_start(*sh, Gtk::PACK_SHRINK);
    auto *cols = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 28));
    const std::vector<std::vector<std::pair<const char *, const char *>>> groups = {
        {{"Space", "Play / pause"}, {"J K L", "Shuttle back / stop / forward"}, {"\u2190 \u2192", "One frame (Shift: 10)"},
         {"\u2191 \u2193", "Previous / next cut"}, {"Home End", "Start / end"}, {"I O", "In / out point"},
         {"M", "Add a marker"}, {", .", "Insert / overwrite from source"}, {"Shift F", "Match frame"}, {"F11", "Fullscreen preview"}, {"Ctrl Shift F", "Focus mode"}},
        {{"S", "Split at the playhead"}, {"F", "Freeze frame (2 s hold)"}, {"Shift C", "Add a caption at the playhead"}, {"Del", "Delete clip or selected keyframe"}, {"Shift Del", "Delete and close the gap"},
         {"[ ]", "Previous / next keyframe"},
         {"V C R", "Select / razor / trim tool"}, {"+ \u2212", "Trim by frames (trim tool)"}, {"N", "Snapping on / off"}, {"Alt \u2190 \u2192", "Nudge the clip"},
         {"T", "Add a title"}, {"= - \\", "Zoom in / out / fit"}, {"Ctrl L", "Link / unlink audio"}},
        {{"Ctrl C X V", "Copy / cut / paste clips"}, {"Ctrl D", "Duplicate"}, {"Ctrl Alt C V", "Copy / paste a grade"}, {"Ctrl A", "Select all"},
         {"Ctrl K", "Search commands"}, {"Ctrl Z", "Undo"}, {"Shift Ctrl Z", "Redo"}, {"Ctrl S", "Save"},
         {"Ctrl I", "Import"}, {"Ctrl E", "Export"}, {"Ctrl R", "Record a voice-over"}, {"?", "This list"}}};
    for (const auto &g : groups) {
        auto *c = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 5));
        for (const auto &[k, w] : g)
            c->pack_start(*kbd_row(k, w), Gtk::PACK_SHRINK);
        cols->pack_start(*c, Gtk::PACK_SHRINK);
    }
    // U2: the hint wraps, the card keeps a margin from the window edges,
    // and in a small window the list scrolls instead of being cut off.
    auto *sbody = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 10));
    auto *ssc = Gtk::manage(new Gtk::ScrolledWindow());
    ssc->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    ssc->set_propagate_natural_width(true);
    ssc->set_propagate_natural_height(true);
    ssc->add(*sbody);
    shortcuts_.set_margin_start(24);
    shortcuts_.set_margin_end(24);
    shortcuts_.set_margin_top(24);
    shortcuts_.set_margin_bottom(24);
    sbody->pack_start(*cols, Gtk::PACK_SHRINK);
    Gtk::Label *shint = dim_text("On the timeline: drag a clip edge to trim (Shift closes the gap), Alt+drag moves "
                                    "one half of a linked clip, Ctrl+wheel zooms, drag the line in a sound clip to set "
                                    "its volume. Ctrl-click or Shift-click adds clips to the selection; drag on empty space for a box. "
                                    "Double-click a divider to reset it. Trim tool: drag a cut to roll it, drag a clip to slip "
                                    "it, Shift+drag to slide it. Drag a keyframe diamond to retime it; right-click a gap to close it.");
    shint->set_line_wrap(true);
    shint->set_max_width_chars(72);
    shint->set_width_chars(40);
    shint->set_xalign(0);
    sbody->pack_start(*shint, Gtk::PACK_SHRINK);
    shortcuts_.pack_start(*ssc, Gtk::PACK_EXPAND_WIDGET);
    window_overlay_.add_overlay(shortcuts_);

    // Quick tour: three short cards, bottom right.
    tour_.get_style_context()->add_class("overlay-card");
    tour_.set_halign(Gtk::ALIGN_END);
    tour_.set_valign(Gtk::ALIGN_END);
    tour_.set_margin_end(24);
    tour_.set_margin_bottom(46);
    tour_.set_size_request(330, -1);
    tour_step_.get_style_context()->add_class("cap");
    tour_step_.set_xalign(0);
    tour_title_.get_style_context()->add_class("h1");
    tour_title_.set_xalign(0);
    tour_text_.set_xalign(0);
    tour_text_.set_line_wrap(true);
    tour_text_.set_max_width_chars(42);
    tour_text_.get_style_context()->add_class("dim");
    tour_.pack_start(tour_step_, Gtk::PACK_SHRINK);
    tour_.pack_start(tour_title_, Gtk::PACK_SHRINK);
    tour_.pack_start(tour_text_, Gtk::PACK_SHRINK);
    auto *tb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    auto *skip = Gtk::manage(new Gtk::Button("Skip tour"));
    skip->get_style_context()->add_class("flat");
    tour_next_ = Gtk::manage(new Gtk::Button("Next"));
    tour_next_->get_style_context()->add_class("accent");
    tb->pack_start(*skip, Gtk::PACK_SHRINK);
    tb->pack_end(*tour_next_, Gtk::PACK_SHRINK);
    tour_.pack_start(*tb, Gtk::PACK_SHRINK);
    skip->signal_clicked().connect([this] {
        app_settings::set_bool("tour-seen", true);
        hide_overlays();
    });
    tour_next_->signal_clicked().connect([this] { show_tour(tour_index_ + 1); });
    window_overlay_.add_overlay(tour_);

    // Toasts: a short note at the top with an optional action.
    auto *tbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 10));
    tbox->get_style_context()->add_class("app-notification");
    tbox->pack_start(toast_label_, Gtk::PACK_SHRINK);
    tbox->pack_start(toast_actions_, Gtk::PACK_SHRINK);
    toast_.add(*tbox);
    toast_.set_halign(Gtk::ALIGN_CENTER);
    toast_.set_valign(Gtk::ALIGN_START);
    toast_.set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    toast_.set_transition_duration(180);
    window_overlay_.add_overlay(toast_);
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&palette_, &shortcuts_, &tour_})
        w->set_no_show_all(true);
    for (Gtk::Widget *w : std::initializer_list<Gtk::Widget *>{&palette_, &shortcuts_, &tour_}) {
        // show_all() on the card's contents once, then the card itself toggles.
        if (auto *c = dynamic_cast<Gtk::Container *>(w))
            for (auto *ch : c->get_children())
                ch->show_all();
    }
}

void MainWindow::collect_commands(Gtk::MenuShell &shell, const std::string &prefix) {
    for (auto *w : shell.get_children()) {
        auto *mi = dynamic_cast<Gtk::MenuItem *>(w);
        if (!mi || dynamic_cast<Gtk::SeparatorMenuItem *>(w) || !mi->get_visible())
            continue;
        std::string label = mi->get_label();
        label.erase(std::remove(label.begin(), label.end(), '_'), label.end());
        if (auto *sub = mi->get_submenu()) {
            if (sub != &recent_menu_)
                collect_commands(*sub, prefix.empty() ? label : prefix + " \u203a " + label);
            continue;
        }
        Command c;
        c.label = label;
        c.path = prefix;
        c.item = mi;
        if (auto *al = dynamic_cast<Gtk::AccelLabel *>(mi->get_child())) {
            guint key = 0;
            Gdk::ModifierType mods;
            al->get_accel(key, mods);
            if (key)
                c.accel = gtk_accelerator_get_label(key, GdkModifierType(mods));
        }
        commands_.push_back(c);
    }
}

void MainWindow::show_palette() {
    hide_overlays();
    if (commands_.empty()) {
        collect_commands(menubar_, "");
        for (std::size_t i = 0; i < commands_.size(); ++i) {
            const auto &c = commands_[i];
            auto *row = Gtk::manage(new Gtk::ListBoxRow());
            row->set_name(std::to_string(i));
            row->get_style_context()->add_class("cmd-row");
            auto *b = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
            auto *l = Gtk::manage(new Gtk::Label(c.label));
            l->set_xalign(0);
            b->pack_start(*l, Gtk::PACK_SHRINK);
            auto *pth = Gtk::manage(new Gtk::Label(c.path));
            pth->get_style_context()->add_class("cmd-path");
            b->pack_start(*pth, Gtk::PACK_SHRINK);
            if (!c.accel.empty()) {
                auto *k = Gtk::manage(new Gtk::Label(c.accel));
                k->get_style_context()->add_class("kbd");
                b->pack_end(*k, Gtk::PACK_SHRINK);
            }
            row->add(*b);
            palette_list_.append(*row);
        }
        palette_list_.show_all();
    }
    palette_entry_.set_text("");
    filter_palette();
    palette_.show();
    palette_entry_.grab_focus();
}

void MainWindow::filter_palette() {
    const Glib::ustring q = palette_entry_.get_text().lowercase();
    Gtk::ListBoxRow *first = nullptr;
    for (std::size_t i = 0; i < commands_.size(); ++i) {
        auto *row = palette_list_.get_row_at_index(int(i));
        if (!row)
            continue;
        const auto &c = commands_[i];
        const Glib::ustring hay = Glib::ustring(c.label + " " + c.path).lowercase();
        // Every word typed must appear.
        bool match = true;
        std::size_t pos = 0;
        while (match && pos < q.size()) {
            std::size_t sp = q.find(' ', pos);
            const Glib::ustring word = q.substr(pos, sp == Glib::ustring::npos ? Glib::ustring::npos : sp - pos);
            if (!word.empty() && hay.find(word) == Glib::ustring::npos)
                match = false;
            if (sp == Glib::ustring::npos)
                break;
            pos = sp + 1;
        }
        const bool on = match && c.item && c.item->get_sensitive();
        row->set_visible(match);
        row->set_sensitive(on || !c.item);
        if (match && on && !first)
            first = row;
    }
    if (first)
        palette_list_.select_row(*first);
    else
        palette_list_.unselect_all();
}

void MainWindow::hide_overlays() {
    palette_.hide();
    shortcuts_.hide();
    tour_.hide();
}

void MainWindow::show_shortcuts(bool on) {
    hide_overlays();
    shortcuts_.set_visible(on);
}

void MainWindow::show_tour(int step) {
    struct Step {
        const char *title, *text;
    };
    static const Step steps[] = {
        {"Bring in your clips", "Click Import (or drop files on the media bin). Video, music and pictures all work."},
        {"Put them on the timeline", "Drag clips from the bin onto the timeline, or double-click one to add it at "
                                     "the playhead. Clips snap to cuts and markers."},
        {"Trim and split", "Drag a clip's edge to trim it. Press S to split at the playhead. Drop a transition from "
                           "the bin onto a cut between two clips."},
        {"Share it", "When it looks right, press Export. Pick a preset; the editor stays usable while it renders. "
                     "Press ? any time for shortcuts, or Ctrl+K to search commands."},
    };
    constexpr int n = int(sizeof steps / sizeof steps[0]);
    if (step >= n) {
        app_settings::set_bool("tour-seen", true);
        hide_overlays();
        return;
    }
    hide_overlays();
    tour_index_ = step;
    tour_step_.set_text("QUICK TOUR  \u00b7  " + std::to_string(step + 1) + " OF " + std::to_string(n));
    tour_title_.set_text(steps[step].title);
    tour_text_.set_text(steps[step].text);
    tour_next_->set_label(step == n - 1 ? "Got it" : "Next");
    tour_.show();
}

void MainWindow::toast(const std::string &text, const std::string &path) {
    toast_label_.set_text(text);
    toast_path_ = path;
    for (auto *w : toast_actions_.get_children()) {
        toast_actions_.remove(*w);
        delete w;
    }
    if (!path.empty()) {
        auto add = [this](const char *label, std::function<void()> fn) {
            auto *b = new Gtk::Button(label);
            b->get_style_context()->add_class("link-like");
            b->signal_clicked().connect(fn);
            toast_actions_.pack_start(*b, Gtk::PACK_SHRINK);
        };
        add("Show in folder", [this] {
            try {
                Gio::AppInfo::launch_default_for_uri(Glib::filename_to_uri(Glib::path_get_dirname(toast_path_)));
            } catch (...) {
                hint("No file manager to show the folder");
            }
        });
        add("Open", [this] {
            try {
                Gio::AppInfo::launch_default_for_uri(Glib::filename_to_uri(toast_path_));
            } catch (...) {
                hint("No app to open that file");
            }
        });
    }
    toast_actions_.show_all();
    toast_.show_all();
    toast_.set_reveal_child(true);
    hint(text);
    toast_timer_.disconnect();
    auto toast_alive = alive_;
    toast_timer_ = Glib::signal_timeout().connect_seconds(
        [this, toast_alive] {
            if (!toast_alive || !*toast_alive)
                return false;
            toast_.set_reveal_child(false);
            return false;
        },
        path.empty() ? 4 : 10);
}

void MainWindow::set_simple_mode(bool on) {
    if (applying_mode_)
        return;
    if (simple_mode_ == on && simple_interface() == on)
        return;
    simple_mode_ = on;
    set_simple_interface(on);
    apply_interface_mode();
    hint(on ? "Simple mode: cut, trim, titles, music, transitions, effects and export. Switch to Advanced for colour, sequences and scopes."
            : "Advanced mode: colour grading, sequences, scopes and interchange.");
}

void MainWindow::apply_interface_mode() {
    applying_mode_ = true;
    simple_mode_ = simple_interface();
    const bool simple = simple_mode_;
    if (inspector_)
        inspector_->set_simple_mode(simple);
    mode_switch_.set_active(simple ? "simple" : "advanced");
    if (mode_simple_item_)
        mode_simple_item_->set_active(simple);
    if (mode_advanced_item_)
        mode_advanced_item_->set_active(!simple);
    auto vis = [simple](Gtk::Widget *w) {
        if (w)
            w->set_visible(!simple);
    };
    vis(seq_top_);
    vis(handoff_item_);
    vis(import_edl_item_);
    vis(sync_item_);
    vis(adjust_item_);
    vis(colour_item_);
    vis(copy_grade_item_);
    vis(paste_grade_item_);
    vis(reset_grade_item_);
    vis(scopes_item_);
    vis(zebras_item_);
    vis(false_item_);
    if (simple) {
        if (scopes_)
            scopes_->hide();
        preview_->set_exposure_overlay("off");
    }
    seq_key_.clear();
    refresh_sequences();
    commands_.clear();
    for (auto *w : palette_list_.get_children())
        palette_list_.remove(*w);
    update_actions();
    applying_mode_ = false;
}

void MainWindow::apply_compact_layout(int width) {
    const bool compact = width < 1400;
    if (compact)
        get_style_context()->add_class("compact-ui");
    else
        get_style_context()->remove_class("compact-ui");
    auto hide_labels = [compact](Gtk::Widget *w) {
        auto *btn = dynamic_cast<Gtk::Button *>(w);
        if (!btn)
            return;
        auto *box = dynamic_cast<Gtk::Box *>(btn->get_child());
        if (!box)
            return;
        for (auto *ch : box->get_children())
            if (auto *lab = dynamic_cast<Gtk::Label *>(ch))
                lab->set_visible(!compact);
    };
    if (search_btn_) {
        search_btn_->set_visible(width >= 900);
        if (auto *box = dynamic_cast<Gtk::Box *>(search_btn_->get_child()))
            for (auto *ch : box->get_children())
                if (auto *lab = dynamic_cast<Gtk::Label *>(ch))
                    lab->set_visible(width >= 980);
    }
    if (export_btn_) {
        if (auto *box = dynamic_cast<Gtk::Box *>(export_btn_->get_child()))
            for (auto *ch : box->get_children())
                if (auto *lab = dynamic_cast<Gtk::Label *>(ch))
                    lab->set_visible(width >= 720);
    }
    for (auto *w : toolbar_.get_children())
        hide_labels(w);
    for (auto *w : timeline_bar_.get_children()) {
        // Keep the Ripple label: it is the mode badge.
        if (w == ripple_)
            continue;
        hide_labels(w);
    }
    zoom_.set_visible(!compact);
    zoom_.set_size_request(compact ? 72 : 130, -1);
    if (preview_)
        preview_->set_compact(compact);
    if (bin_)
        bin_->set_compact(compact);
    if (inspector_)
        inspector_->set_compact(compact);
    if (timeline_)
        timeline_->set_compact(compact);
    timeline_box_.set_size_request(-1, compact ? 160 : 220);
    if (panes_set_ && last_compact_ != int(compact)) {
        auto alive = alive_;
        Glib::signal_idle().connect_once([this, alive] {
            if (alive && *alive)
                fit_default_timeline();
        });
    }
    last_compact_ = int(compact);
}

void MainWindow::set_focus_mode(bool on) {
    if (fullscreen_)
        return;
    focus_mode_ = on;
    bin_scroll_.set_visible(!on);
    inspector_scroll_.set_visible(!on);
    bin_->set_visible(!on);
    inspector_->set_visible(!on);
    if (on)
        get_style_context()->add_class("focus-mode");
    else
        get_style_context()->remove_class("focus-mode");
    hint(on ? "Focus mode: just the preview and the timeline. Ctrl+Shift+F brings the panels back." : "");
}

void MainWindow::clamp_panes() {
    const int w = std::max(1, get_allocated_width());
    // Use the window width, not a stale paned allocation: after a shrink from
    // 1440 to 800 the old preview divider would otherwise crush the inspector.
    const int inspector_min = w < 1000 ? 220 : 310;
    const int preview_min = 120;
    const int handles = paned_handle_width(top_left_) + paned_handle_width(top_right_);
    const int bin_max = std::max(80, w - preview_min - inspector_min - handles);
    const int bin = std::clamp(top_left_.get_position(), 80, bin_max);
    if (bin != top_left_.get_position())
        top_left_.set_position(bin);
    const int right_alloc = top_right_.get_allocated_width();
    const int right_w = right_alloc > 1 ? right_alloc : std::max(1, w - bin - paned_handle_width(top_left_));
    const int preview = std::clamp(top_right_.get_position(), preview_min,
                                   std::max(preview_min, right_w - inspector_min - paned_handle_width(top_right_)));
    if (preview != top_right_.get_position())
        top_right_.set_position(preview);
    const int vh = std::max(1, vertical_.get_allocated_height());
    const int top = std::clamp(vertical_.get_position(), 80, std::max(80, vh - 120));
    if (top != vertical_.get_position())
        vertical_.set_position(top);
}

void MainWindow::restore_layout() {
    const int w = get_allocated_width(), h = get_allocated_height();
    const int inspector_min = w < 1000 ? 220 : 310;
    // Default a little wider than the old 250 px pane so reflowed pages fit,
    // while the preview stays the large centre view. A saved preview width
    // is kept when it still leaves the inspector at least inspector_min.
    const int inspector_default = w < 1000 ? inspector_min : 320;
    const int handles = paned_handle_width(top_left_) + paned_handle_width(top_right_);
    const int bin_min = w < 900 ? 292 : 310;
    const int bin = std::clamp(std::max(bin_min, app_settings::get_int("bin-width", bin_min)), 80,
                               std::max(80, w - 120 - inspector_min - handles));
    top_left_.set_position(bin);
    const int preview_fallback = std::max(120, w - bin - inspector_default - handles);
    top_right_.set_position(std::clamp(app_settings::get_int("preview-width", preview_fallback), 120,
                                       std::max(120, w - bin - inspector_min - handles)));
    const int saved_top = app_settings::get_int("top-height", -1);
    use_default_split_ = saved_top < 0;
    place_vertical_split(std::clamp(saved_top >= 0 ? saved_top : (h < 700 ? default_top_height(std::max(h, 1)) : int(h * 0.52)),
                                    120, std::max(120, h - 160)));
    if (saved_top < 0) {
        // Nothing saved: once the panes have their real size, make room for
        // the timeline's tracks (review-1 V3).
        auto alive = alive_;
        Glib::signal_timeout().connect_once(
            [this, alive] {
                if (alive && *alive)
                    apply_default_split();
            },
            250);
        Glib::signal_timeout().connect_once(
            [this, alive] {
                if (alive && *alive)
                    fit_default_timeline();
            },
            600);
        Glib::signal_timeout().connect_once(
            [this, alive] {
                if (alive && *alive)
                    fit_default_timeline();
            },
            1200);
    }
}

void MainWindow::place_vertical_split(int pos) {
    const int have = top_left_.get_allocated_height();
    if (vertical_.get_position() == pos && (have <= 0 || std::abs(have - pos) <= 2))
        return;
    vertical_.set_position(pos);
    // GtkPaned stores the divider position, but this GTK build can leave the
    // top pane at its old height while the timeline moves up. The panes then
    // overlap, and the covered ruler stays black after the split catches up.
    const int applied = vertical_.get_position();
    if (get_mapped() && vertical_.get_allocated_height() > 0 && (have <= 0 || std::abs(have - applied) > 2)) {
        gtk_widget_queue_allocate(GTK_WIDGET(vertical_.gobj()));
        queue_resize();
    }
    repaint_layout();
}

void MainWindow::repaint_layout() {
    if (timeline_)
        timeline_->repaint();
    if (preview_)
        preview_->repaint();
    timeline_bar_scroll_.set_redraw_on_allocate(true);
    timeline_bar_.set_redraw_on_allocate(true);
    timeline_bar_scroll_.queue_draw();
    timeline_bar_.queue_draw();
    for (auto *child : timeline_bar_.get_children())
        child->queue_draw();
    timeline_box_.queue_draw();
    if (auto win = get_window())
        win->invalidate_rect(Gdk::Rectangle(0, 0, get_allocated_width(), get_allocated_height()), true);
    queue_draw();
    // A full-window invalidate can leave the compact timeline bar or the
    // preview transport black until those widgets are asked to draw again.
    if (preview_)
        preview_->repaint();
    timeline_bar_scroll_.queue_draw();
    timeline_bar_.queue_draw();
    for (auto *child : timeline_bar_.get_children())
        child->queue_draw();
}

void MainWindow::apply_default_split() {
    if (!timeline_ || !panes_set_)
        return;
    if (!use_default_split_ && get_allocated_height() >= 700)
        return;
    const int vh = vertical_.get_allocated_height();
    if (vh <= 200)
        return;
    place_vertical_split(default_top_height(vh));
}

// Review-1 V3: by default the timeline is tall enough for V1 and A1 in
// full (the top keeps at least 220 px for the preview).
int MainWindow::default_top_height(int h) {
    int bar_min = 0, bar_nat = 0;
    timeline_bar_.get_preferred_height(bar_min, bar_nat);
    // timeline_box_ is an lve-panel: 4 px margin and a 1 px border on each
    // side, plus the paned handle. Without that chrome the last track clips.
    const int chrome = 28;
    const int need = bar_nat + timeline_->height_to_first_audio() + chrome;
    const int all = bar_nat + timeline_->height_for_tracks() + chrome;
    // Short windows (~800x600): keep Titles + Video 1 + Audio 1 on screen;
    // the timeline scrolls so Video 2 and Audio 2 stay reachable.
    if (get_allocated_height() < 700)
        return std::max(200, h - std::max(need + 16, get_allocated_height() <= 600 ? 168 : 280));
    // Mid-size and larger windows: show every default track when the preview
    // can keep at least 160 px. Extra room keeps the last audio row clear of
    // the panel border after a resize.
    if (h - all >= 160)
        return std::max(160, h - all - 28);
    return std::max(std::min(int(h * 0.52), h - need), std::min(220, int(h * 0.52)));
}

void MainWindow::fit_default_timeline() {
    if (!timeline_ || !panes_set_ || !use_default_split_)
        return;
    apply_default_split();
    auto alive = alive_;
    Glib::signal_timeout().connect_once(
        [this, alive] {
            if (!alive || !*alive)
                return;
            if (!timeline_ || !use_default_split_ || get_allocated_height() < 700)
                return;
            const int need_h = timeline_->height_for_tracks();
            const int have_h = timeline_->get_allocated_height();
            if (have_h > 0 && have_h < need_h)
                place_vertical_split(std::max(120, vertical_.get_position() - (need_h - have_h)));
        },
        80);
}

void MainWindow::save_layout() {
    app_settings::set_int("bin-width", top_left_.get_position());
    app_settings::set_int("preview-width", top_right_.get_position());
    // Keep the default vertical split unsaved so a later resize can re-fit
    // the tracks. A saved top-height is treated as a divider the user chose.
    if (!use_default_split_)
        app_settings::set_int("top-height", vertical_.get_position());
}

void MainWindow::reset_divider(Gtk::Paned &p) {
    const int w = get_allocated_width(), h = get_allocated_height();
    if (&p == &top_left_)
        p.set_position(250);
    else if (&p == &top_right_)
        p.set_position(std::max(300, top_right_.get_allocated_width() - 380 - paned_handle_width(top_right_)));
    else {
        use_default_split_ = true;
        app_settings::set_int("top-height", -1);
        place_vertical_split(default_top_height(vertical_.get_allocated_height()));
    }
    (void)w;
    (void)h;
    hint("Divider reset");
}

void MainWindow::cmd_sample() {
    if (!confirm_discard())
        return;
    if (sample_thread_.joinable())
        return;  // already making it
    const char *v = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
    const std::string base = v && Glib::file_test(v, Glib::FILE_TEST_IS_DIR) ? v : Glib::get_home_dir();
    const std::string dir = Glib::build_filename(base, "Lunduke Video Editor Sample");
    const std::string existing = Glib::build_filename(dir, "Desk Tour.lve");
    if (Glib::file_test(existing, Glib::FILE_TEST_EXISTS)) {
        open_project(existing);
        return;
    }
    preview_->set_busy("Making the sample project\u2026");
    sample_result_.clear();
    sample_thread_ = std::thread([this, dir] {
        std::string out;
        try {
            g_mkdir_with_parents(dir.c_str(), 0755);
            out = make_demo(dir, false);
        } catch (...) {
            out.clear();
        }
        sample_result_ = out;
        sample_done_.emit();
    });
}

void MainWindow::cmd_about() {
    Gtk::AboutDialog dialog;
    dialog.set_transient_for(*this);
    dialog.set_program_name("Lunduke Video Editor");
    dialog.set_version(LVE_VERSION);
    dialog.set_comments("A simple, fast video editor for LCOS.");
    dialog.set_copyright("Copyright \u00a9 2026 Bryan Lunduke");
    dialog.set_license_type(Gtk::LICENSE_GPL_3_0);
    dialog.set_logo_icon_name("org.lunduke.LundukeVideoEditor");
    dialog.set_website("https://github.com/BryanLunduke/LundukeVideoEditor");
    dialog.run();
}

// ---------------------------------------------------------------- bench

void MainWindow::bench_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::fputs(buf, stdout);
    std::fflush(stdout);
    if (bench_file_) {
        std::fputs(buf, bench_file_);
        std::fflush(bench_file_);
    }
}

// Same phases as the spike bench, on the open project (100 ms ticks):
//   0-2  play in real time 8 s: Full, Half, Half + proxies
//   3-4  play uncapped 6 s: Full, Half
//   5-7  25 random scrubs: Full, Half, Half + proxies
//   8    10 opacity edits on a picture-in-picture clip, Half
void MainWindow::bench_step() {
    struct Phase {
        const char *name;
        const char *quality;
        bool proxies, play, uncapped;
        int ticks;
    };
    static const Phase phases[] = {
        {"play Full (real time)", "full", false, true, false, 105},
        {"play Half (real time)", "half", false, true, false, 105},
        {"play Half + proxies (real time)", "half", true, true, false, 105},
        {"play Full (uncapped)", "full", false, true, true, 70},
        {"play Half (uncapped)", "half", false, true, true, 70},
        {"scrub Full", "full", false, false, false, 104},
        {"scrub Half", "half", false, false, false, 104},
        {"scrub Half + proxies", "half", true, false, false, 104},
        {"edit opacity, Half", "half", false, false, false, 44},
    };
    constexpr int n = int(sizeof phases / sizeof phases[0]);
    if (bench_phase_ >= n) {
        bench_log("memory: peak RSS %.0f MB, RSS now %.0f MB\n", rss_kb("VmHWM:") / 1024.0, rss_kb("VmRSS:") / 1024.0);
        bench_log("gl: %s\n", preview_->area().gl_renderer().c_str());
        bench_log("sound: %s\n", preview_->engine().sound_ok() ? "ok" : preview_->engine().sound_error().c_str());
        bench_phase_ = -2;
        auto alive = alive_;
        Glib::signal_idle().connect_once([this, alive] {
            if (alive && *alive)
                hide();
        });
        return;
    }
    const Phase &p = phases[bench_phase_];
    static std::mt19937 rng(7);
    auto &engine = preview_->engine();
    if (bench_tick_ == 0) {
        const bool proxies = p.proxies;
        engine.set_proxy_lookup([this, proxies](const std::string &path) {
            return proxies ? editor_.analyzer.proxy_for(path) : std::string();
        });
        engine.media_changed();
        preview_->set_quality(p.quality);
        engine.set_uncapped(p.uncapped);
        if (p.play)
            preview_->play(1.0);
        else
            preview_->pause();
        bench_samples_.clear();
        preview_->on_seek_shown = [this] {
            if (bench_phase_ >= 5 && bench_phase_ <= 7)
                bench_samples_.push_back(preview_->last_seek_ms());
        };
        preview_->on_edit_shown = [this] {
            if (bench_phase_ == 8)
                bench_samples_.push_back(preview_->last_edit_ms());
        };
        if (!bench_clip_) {
            // A picture-in-picture or overlay clip to edit.
            for (const auto &t : editor_.project.tracks)
                for (const auto &c : t.clips)
                    if (!bench_clip_ && t.picture() && !c.fit && c.kind == ClipKind::Media)
                        bench_clip_ = c.id;
            for (const auto &t : editor_.project.tracks)
                for (const auto &c : t.clips)
                    if (!bench_clip_ && t.picture())
                        bench_clip_ = c.id;
        }
    }
    // Measure after a warm-up: 1 s for graphs and decoders, 2.5 s when
    // playing (the sound server can take a second to start a stream).
    if (bench_tick_ == (p.play && !p.uncapped ? 25 : 10)) {
        bench_t0_ = Clock::now();
        bench_displayed0_ = preview_->area().displayed();
        const auto s = engine.stats();
        bench_rendered0_ = s.rendered;
        bench_skipped0_ = s.skipped;
        bench_pos0_ = engine.position();
    }
    if (!p.play && bench_tick_ >= 10 && (bench_tick_ - 10) % 4 == 0 && bench_tick_ < p.ticks - 2) {
        if (bench_phase_ == 8) {
            const int id = bench_clip_;
            const Micros at = editor_.project.clip(id) ? editor_.project.clip(id)->start + kSecond : 0;
            if (bench_tick_ == 10)
                preview_->seek(at);
            const double v = (40 + 6 * ((bench_tick_ - 10) / 4)) / 100.0;
            editor_.edit("Opacity", [id, v](Project &pr) {
                Clip *c = pr.clip(id);
                if (!c)
                    return false;
                c->xf.opacity = v;
                return true;
            });
        } else {
            const double len = std::max(1.0, double(editor_.project.duration()) / kSecond - 0.5);
            std::uniform_real_distribution<double> pos(0, len);
            preview_->seek(Micros(pos(rng) * kSecond));
        }
    }
    ++bench_tick_;
    if (bench_tick_ >= p.ticks) {
        const double secs = ms_since(bench_t0_) / 1000.0;
        const auto s = engine.stats();
        if (p.play) {
            bench_log("%-34s shown %5.1f fps, rendered %5.1f fps, skipped %ld frames in %.1f s, clock %.2fx\n", p.name,
                      (preview_->area().displayed() - bench_displayed0_) / secs, (s.rendered - bench_rendered0_) / secs,
                      s.skipped - bench_skipped0_, secs,
                      p.uncapped ? 0.0 : double(engine.position() - bench_pos0_) / kSecond / secs);
        } else {
            const Summary q = summarize(bench_samples_);
            bench_log("%-34s %zu samples, request to screen: median %.0f ms, p95 %.0f ms, max %.0f ms\n", p.name,
                      bench_samples_.size(), q.median, q.p95, q.max);
        }
        preview_->pause();
        engine.set_uncapped(false);
        ++bench_phase_;
        bench_tick_ = 0;
    }
}
