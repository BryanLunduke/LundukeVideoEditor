// SPDX-License-Identifier: GPL-3.0-or-later
#include "main_window.hpp"

#include "engine/effects.hpp"
#include "engine/overlay_render.hpp"
#include "engine/project_io.hpp"
#include "ui/ui_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <fstream>
#include <random>

#ifndef LVE_VERSION
#define LVE_VERSION "0.1.0"
#endif

using namespace lve;
using Clock = std::chrono::steady_clock;

namespace {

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

const char *kCss = R"CSS(
.lve-toolbar { padding: 4px 6px; border-bottom: 1px solid alpha(#000, 0.25); }
.lve-toolbar button { padding: 2px 8px; }
.lve-project-name { font-weight: bold; }
.lve-timeline-bar { padding: 2px 6px; border-top: 1px solid alpha(#000, 0.25); border-bottom: 1px solid alpha(#000, 0.25); }
.lve-preview { background-color: #101216; }
.lve-transport { background-color: #1b1e24; color: #e6e6e6; }
.lve-transport label { color: #e6e6e6; }
.lve-play { min-width: 40px; }
.lve-media-tile { padding: 4px; border-radius: 4px; }
.lve-effect-card { border-radius: 4px; }
.lve-status { padding: 2px 8px; border-top: 1px solid alpha(#000, 0.2); font-size: 90%; }
button.suggested-action { background-image: none; background-color: #4caf50; color: white; }
button.suggested-action:disabled { background-color: #a5c9a7; color: alpha(white, 0.7); }
)CSS";

bool is_text_widget(Gtk::Widget *w) {
    return w && (GTK_IS_EDITABLE(w->gobj()) || GTK_IS_TEXT_VIEW(w->gobj()));
}

std::string basename_no_ext(const std::string &path) {
    std::string b = Glib::path_get_basename(path);
    const auto dot = b.rfind('.');
    return dot == std::string::npos ? b : b.substr(0, dot);
}

}  // namespace

MainWindow::MainWindow(WindowOptions options) : opt_(std::move(options)) {
    set_title("Lunduke Video Editor");
    set_default_size(1440, 900);
    set_icon_name("org.lunduke.LundukeVideoEditor");

    auto css = Gtk::CssProvider::create();
    try {
        css->load_from_data(kCss);
        Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), css,
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    } catch (const Glib::Error &) {
    }

    if (opt_.open.empty())
        editor_.reset();

    bin_ = std::make_unique<MediaBin>(editor_);
    preview_ = std::make_unique<PreviewPanel>(editor_);
    inspector_ = std::make_unique<Inspector>(editor_);
    timeline_ = std::make_unique<TimelineView>(editor_);

    build_actions();
    build_menu();
    build_toolbar();
    build_timeline_bar();

    root_.pack_start(menubar_, Gtk::PACK_SHRINK);
    root_.pack_start(toolbar_, Gtk::PACK_SHRINK);
    bin_->set_size_request(260, -1);
    top_right_.pack1(*preview_, true, false);
    top_right_.pack2(*inspector_, false, false);
    top_left_.pack1(*bin_, false, false);
    top_left_.pack2(top_right_, true, false);
    timeline_box_.pack_start(timeline_bar_, Gtk::PACK_SHRINK);
    timeline_box_.pack_start(*timeline_, Gtk::PACK_EXPAND_WIDGET);
    timeline_box_.set_size_request(-1, 220);
    vertical_.pack1(top_left_, true, false);
    vertical_.pack2(timeline_box_, true, false);
    root_.pack_start(vertical_, Gtk::PACK_EXPAND_WIDGET);
    status_.get_style_context()->add_class("lve-status");
    status_left_.set_xalign(0);
    status_left_.set_ellipsize(Pango::ELLIPSIZE_END);
    status_right_.set_xalign(1);
    status_.pack_start(status_left_, Gtk::PACK_EXPAND_WIDGET);
    status_.pack_end(status_right_, Gtk::PACK_SHRINK);
    root_.pack_start(status_, Gtk::PACK_SHRINK);
    add(root_);

    // Wiring.
    editor_.signal_file.connect([this] { update_title(); });
    editor_.signal_changed.connect([this] { update_actions(); });
    editor_.signal_selection.connect([this] { update_actions(); });
    editor_.signal_playhead.connect([this](bool) { timeline_->ensure_visible(editor_.playhead()); });
    editor_.signal_media.connect([this] { update_status(); });
    timeline_->signal_seek.connect([this](Micros t) {
        preview_->seek(t);
    });
    timeline_->signal_hint.connect([this](const std::string &t) { hint(t); });
    timeline_->signal_clip_menu.connect(sigc::mem_fun(*this, &MainWindow::clip_menu));
    timeline_->signal_clip_activate.connect([this](int id) {
        const Clip *c = editor_.project.clip(id);
        if (c && c->kind == ClipKind::Text)
            inspector_->show_text_tab();
        else
            inspector_->set_current_page(0);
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
    bin_->signal_activate.connect([this](const std::string &id) { place_from_bin(id); });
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
    update_title();
    update_actions();
    update_status();
    // Pane sizes follow the window the first time it is laid out.
    signal_size_allocate().connect([this](Gtk::Allocation &a) {
        if (panes_set_ || a.get_width() < 600)
            return;
        panes_set_ = true;
        top_left_.set_position(260);
        top_right_.set_position(std::max(300, a.get_width() - 260 - 410));
        vertical_.set_position(int(a.get_height() * 0.50));
    });

    autosave_ = Glib::signal_timeout().connect_seconds(sigc::mem_fun(*this, &MainWindow::autosave_tick), 60);
    status_timer_ = Glib::signal_timeout().connect_seconds(
        [this] {
            update_status();
            return true;
        },
        1);

    if (!opt_.open.empty()) {
        if (!open_project(opt_.open))
            editor_.reset();
    }
    if (opt_.bench_out.empty() && !opt_.no_recovery)
        Glib::signal_idle().connect_once([this] { check_recovery(); });

    if (!opt_.bench_out.empty()) {
        bench_file_ = std::fopen(opt_.bench_out.c_str(), "w");
        Glib::signal_timeout().connect(
            [this] {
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
    autosave_.disconnect();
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
    add_action("project-settings", [this] { cmd_project_settings(); });
    add_action("quit", [this] {
        if (confirm_discard()) {
            closing_ = true;
            editor_.remove_autosave();
            hide();
        }
    });
    add_action("undo", [this] { editor_.undo(); });
    add_action("redo", [this] { editor_.redo(); });
    add_action("split", [this] { cmd_split(); });
    add_action("delete", [this] { cmd_delete(false); });
    add_action("ripple-delete", [this] { cmd_delete(true); });
    add_action("select-none", [this] { editor_.select(0); });
    add_action("toggle-link", [this] { cmd_toggle_link(); });
    add_action("detach-audio", [this] { cmd_detach_audio(); });
    add_action("crossfade", [this] { cmd_crossfade(true); });
    add_action("no-crossfade", [this] { cmd_crossfade(false); });
    add_action("add-text", [this] { cmd_add_text("Lower third"); });
    add_action("reset-placement", [this] {
        const int id = editor_.selected();
        editor_.edit("Reset placement", [id](Project &p) {
            Clip *c = p.clip(id);
            if (!c || !p.editable(id) || c->kind == ClipKind::Text)
                return false;
            c->fit = true;
            c->xf = Transform();
            return true;
        });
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
    }, true);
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
    item(*file, "_Open\u2026", "open", "<Primary>o");
    auto *recent = Gtk::manage(new Gtk::MenuItem("Open _Recent", true));
    recent->set_submenu(recent_menu_);
    file->append(*recent);
    file->signal_show().connect([this] { rebuild_recent(); });
    item(*file, "_Save", "save", "<Primary>s");
    item(*file, "Save _As\u2026", "save-as", "<Primary><Shift>s");
    sep(*file);
    item(*file, "_Import Media\u2026", "import", "<Primary>i");
    item(*file, "_Export\u2026", "export", "<Primary>e");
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
    sep(*edit);
    item(*edit, "Select _None", "select-none", "Escape");

    auto *clip = top(menubar_, "_Clip");
    item(*clip, "_Link / Unlink Audio", "toggle-link", "<Primary>l");
    item(*clip, "_Detach Audio", "detach-audio");
    sep(*clip);
    item(*clip, "Add _Crossfade (1 s)", "crossfade");
    item(*clip, "_Remove Crossfade", "no-crossfade");
    sep(*clip);
    item(*clip, "Add _Text", "add-text", "t");
    item(*clip, "Reset _Placement", "reset-placement");

    auto *track = top(menubar_, "_Track");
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
    item(*view, "Full_screen Preview", "fullscreen", "F11");

    auto *help = top(menubar_, "_Help");
    item(*help, "_Keyboard Shortcuts", "shortcuts");
    item(*help, "_About", "about", "F1");
}

void MainWindow::build_toolbar() {
    toolbar_.get_style_context()->add_class("lve-toolbar");
    auto add = [this](const std::string &icon, const std::string &fb, const std::string &tip, const std::string &action,
                      const std::string &label = "") {
        auto *b = icon_button(icon, fb, tip, label);
        gtk_actionable_set_action_name(GTK_ACTIONABLE(b->gobj()), ("win." + action).c_str());
        toolbar_.pack_start(*b, Gtk::PACK_SHRINK);
        return b;
    };
    add("document-new", "New", "New project (Ctrl+N)", "new");
    add("document-open", "Open", "Open a project (Ctrl+O)", "open");
    add("document-save", "Save", "Save (Ctrl+S)", "save");
    toolbar_.pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL)), Gtk::PACK_SHRINK, 4);
    add("edit-undo", "Undo", "Undo (Ctrl+Z)", "undo");
    add("edit-redo", "Redo", "Redo (Shift+Ctrl+Z)", "redo");
    toolbar_.pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL)), Gtk::PACK_SHRINK, 4);
    add("list-add", "+", "Import media (Ctrl+I)", "import", "Import");
    add("insert-text", "T", "Add a text title at the playhead (T)", "add-text", "Text");
    project_label_.get_style_context()->add_class("lve-project-name");
    toolbar_.set_center_widget(project_label_);
    auto *exp = icon_button("document-send", "", "Export the video (Ctrl+E)", "Export");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(exp->gobj()), "win.export");
    exp->get_style_context()->add_class("suggested-action");
    toolbar_.pack_end(*exp, Gtk::PACK_SHRINK);
}

void MainWindow::build_timeline_bar() {
    timeline_bar_.get_style_context()->add_class("lve-timeline-bar");
    tool_select_ = icon_toggle("edit-select", "\u2196", "Select and move (V)", "");
    tool_razor_ = icon_toggle("edit-cut", "\u2702", "Razor: click a clip to split it (C)", "");
    tool_select_->set_active(true);
    tool_select_->signal_toggled().connect([this] {
        if (tool_select_->get_active()) {
            tool_razor_->set_active(false);
            timeline_->set_tool(TimelineView::Tool::Select);
        } else if (!tool_razor_->get_active()) {
            tool_select_->set_active(true);
        }
    });
    tool_razor_->signal_toggled().connect([this] {
        if (tool_razor_->get_active()) {
            tool_select_->set_active(false);
            timeline_->set_tool(TimelineView::Tool::Razor);
        } else if (!tool_select_->get_active()) {
            tool_select_->set_active(true);
        }
    });
    timeline_bar_.pack_start(*tool_select_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*tool_razor_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL)), Gtk::PACK_SHRINK, 4);
    auto addb = [this](const std::string &icon, const std::string &fb, const std::string &tip, const std::string &action) {
        auto *b = icon_button(icon, fb, tip);
        gtk_actionable_set_action_name(GTK_ACTIONABLE(b->gobj()), ("win." + action).c_str());
        timeline_bar_.pack_start(*b, Gtk::PACK_SHRINK);
    };
    addb("edit-cut", "Split", "Split at the playhead (S)", "split");
    addb("edit-delete", "Delete", "Delete (Del). Shift+Del closes the gap", "delete");
    addb("bookmark-new", "Marker", "Add a marker (M)", "marker");
    timeline_bar_.pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL)), Gtk::PACK_SHRINK, 4);
    snap_ = icon_toggle("", "Snap", "Snap edges to clips, markers and the playhead (N)", "");
    snap_->set_active(true);
    snap_->signal_toggled().connect([this] {
        timeline_->snapping = snap_->get_active();
        auto a = Glib::RefPtr<Gio::SimpleAction>::cast_dynamic(actions_->lookup_action("snapping"));
        if (a)
            a->set_state(Glib::Variant<bool>::create(timeline_->snapping));
    });
    ripple_ = icon_toggle("", "Ripple", "Ripple: trims and deletes move later clips to close gaps", "");
    ripple_->signal_toggled().connect([this] { timeline_->ripple = ripple_->get_active(); });
    link_ = icon_toggle("", "Linked", "Move linked video and audio together (hold Alt to move one)", "");
    link_->set_active(true);
    link_->signal_toggled().connect([this] { timeline_->linked = link_->get_active(); });
    timeline_bar_.pack_start(*snap_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*ripple_, Gtk::PACK_SHRINK);
    timeline_bar_.pack_start(*link_, Gtk::PACK_SHRINK);

    auto *fit = icon_button("zoom-fit-best", "Fit", "Zoom to fit (\\)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(fit->gobj()), "win.zoom-fit");
    timeline_bar_.pack_end(*fit, Gtk::PACK_SHRINK);
    auto *zin = icon_button("zoom-in", "+", "Zoom in (=)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(zin->gobj()), "win.zoom-in");
    timeline_bar_.pack_end(*zin, Gtk::PACK_SHRINK);
    zoom_.set_range(std::log2(2.0), std::log2(800.0));
    zoom_.set_draw_value(false);
    zoom_.set_size_request(140, -1);
    zoom_.set_value(std::log2(timeline_->zoom()));
    zoom_.signal_value_changed().connect([this] {
        if (!syncing_zoom_)
            timeline_->set_zoom(std::pow(2.0, zoom_.get_value()));
    });
    timeline_bar_.pack_end(zoom_, Gtk::PACK_SHRINK);
    auto *zout = icon_button("zoom-out", "\u2212", "Zoom out (-)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(zout->gobj()), "win.zoom-out");
    timeline_bar_.pack_end(*zout, Gtk::PACK_SHRINK);
}

// ---------------------------------------------------------------- state

void MainWindow::update_title() {
    const std::string name = editor_.display_name();
    set_title((editor_.dirty() ? "\u2022 " : "") + name + " \u2014 Lunduke Video Editor");
    project_label_.set_text(name + (editor_.dirty() ? "  (unsaved)" : ""));
}

void MainWindow::update_actions() {
    const Project &p = editor_.project;
    const int id = editor_.selected();
    const Clip *c = p.clip(id);
    const bool editable = c && p.editable(id);
    enable("undo", editor_.history.can_undo());
    enable("redo", editor_.history.can_redo());
    enable("delete", editable);
    enable("ripple-delete", editable);
    enable("split", p.duration() > 0);
    enable("toggle-link", editable && (c->link || (c->pair && p.clip(c->pair))));
    enable("detach-audio", editable && c->link && p.track_of(id)->kind != TrackKind::Audio);
    enable("crossfade", editable && p.previous_adjacent(id) && c->transition == 0);
    enable("no-crossfade", editable && c->transition > 0);
    enable("reset-placement", editable && c->kind != ClipKind::Text && p.track_of(id)->picture());
    enable("export", p.duration() > 0);
    enable("add-video-track", p.count_tracks(TrackKind::Video) < Project::kMaxVideoTracks);
    enable("add-overlay-track", p.count_tracks(TrackKind::Overlay) < Project::kMaxOverlayTracks);
    enable("add-audio-track", p.count_tracks(TrackKind::Audio) < Project::kMaxAudioTracks);
    update_title();
}

void MainWindow::hint(const std::string &text) { status_left_.set_text(text); }

void MainWindow::update_status() {
    const AnalyzerStatus a = editor_.analyzer.status();
    std::string right;
    if (a.queued > 0) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "Preparing %s (%.0f%%)%s", a.current.c_str(), a.progress * 100,
                      a.queued > 1 ? (" + " + std::to_string(a.queued - 1) + " more").c_str() : "");
        right = buf;
    } else if (a.proxies_wanted > 0) {
        right = "Proxies " + std::to_string(a.proxies_ready) + "/" + std::to_string(a.proxies_wanted);
    }
    const std::string q = preview_->quality();
    right += (right.empty() ? "" : "   \u00b7   ") + std::string("Preview ") +
             (q == "full" ? "Full" : q == "quarter" ? "Quarter" : "Half");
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

bool MainWindow::confirm_discard() {
    if (!editor_.dirty() || (editor_.project.duration() == 0 && editor_.project.media.empty() && editor_.path().empty()))
        return true;
    Gtk::MessageDialog d(*this, "Save changes to \u201c" + editor_.display_name() + "\u201d?", false,
                         Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
    d.set_secondary_text("Your changes will be lost if you don't save them.");
    d.add_button("Do_n't Save", Gtk::RESPONSE_NO);
    d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
    d.add_button("_Save", Gtk::RESPONSE_YES);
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
        message(*this, "Could not open \u201c" + Glib::path_get_basename(path) + "\u201d", error);
        return false;
    }
    if (!missing.empty()) {
        std::string list;
        for (std::size_t i = 0; i < missing.size() && i < 8; ++i)
            list += missing[i] + "\n";
        if (missing.size() > 8)
            list += "\u2026and " + std::to_string(missing.size() - 8) + " more\n";
        message(*this, std::to_string(missing.size()) + " media file(s) are missing",
                list + "\nThe clips stay on the timeline and show as offline. Put the files back and reopen the project.",
                Gtk::MESSAGE_WARNING);
    }
    timeline_->zoom_to_fit();
    preview_->seek(0);
    hint("Opened " + path);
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
    if (d.run() != Gtk::RESPONSE_ACCEPT)
        return;
    std::vector<std::string> files = d.get_filenames();
    d.hide();
    import_files(files, 0, 0, false);
}

void MainWindow::import_files(const std::vector<std::string> &files, Micros at, int track, bool place) {
    std::vector<std::string> failed;
    Micros t = at;
    int n = 0;
    for (const auto &f : files) {
        std::string error;
        if (!editor_.import(f, &error)) {
            failed.push_back(Glib::path_get_basename(f) + ": " + error);
            continue;
        }
        ++n;
        if (place) {
            const int id = editor_.place(f, t, track);
            if (const Clip *c = editor_.project.clip(id)) {
                t = c->end();
                editor_.select(id);
            }
        }
    }
    if (n)
        hint("Imported " + std::to_string(n) + " file(s)" + (place ? " onto the timeline" : ""));
    if (!failed.empty()) {
        std::string list;
        for (const auto &x : failed)
            list += x + "\n";
        message(*this, "Some files could not be imported", list, Gtk::MESSAGE_WARNING);
    }
}

void MainWindow::place_from_bin(const std::string &id) {
    if (id.rfind("title:", 0) == 0) {
        cmd_add_text(id.substr(6));
        return;
    }
    if (id == "transition:crossfade") {
        cmd_crossfade(true);
        return;
    }
    const int clip = editor_.place(id, editor_.playhead(), 0);
    if (clip)
        editor_.select(clip);
    else
        hint("No free space at the playhead for that clip");
}

void MainWindow::cmd_export() {
    if (editor_.project.duration() <= 0) {
        hint("Nothing to export: the timeline is empty");
        return;
    }
    preview_->pause();
    export_ = std::make_unique<ExportDialog>(*this, editor_);
    export_->signal_hide().connect([this] {
        Glib::signal_idle().connect_once([this] {
            if (export_ && !export_->last_file().empty())
                hint("Exported " + export_->last_file());
            export_.reset();
        });
    });
    export_->show();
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
    auto *l1 = Gtk::manage(new Gtk::Label("Frame size"));
    auto *l2 = Gtk::manage(new Gtk::Label("Frame rate"));
    g->attach(*l1, 0, 0);
    g->attach(size, 1, 0);
    g->attach(*l2, 0, 1);
    g->attach(fps, 1, 1);
    d.get_content_area()->pack_start(*g);
    d.show_all();
    if (d.run() != Gtk::RESPONSE_OK)
        return;
    int w = 0, h = 0, fn = 0, fd = 1;
    std::sscanf(size.get_active_id().c_str(), "%dx%d", &w, &h);
    std::sscanf(fps.get_active_id().c_str(), "%d/%d", &fn, &fd);
    if (w < 16 || h < 16 || fn <= 0 || fd <= 0)
        return;
    editor_.edit("Project settings", [=](Project &pr) {
        if (pr.width == w && pr.height == h && pr.fps_num == fn && pr.fps_den == fd)
            return false;
        pr.width = w & ~1;
        pr.height = h & ~1;
        pr.fps_num = fn;
        pr.fps_den = fd;
        return true;
    });
}

void MainWindow::check_recovery() {
    auto list = Editor::find_recoveries();
    for (const auto &r : list) {
        const std::string name = r.original.empty() ? "an untitled project" : "\u201c" + Glib::path_get_basename(r.original) + "\u201d";
        Gtk::MessageDialog d(*this, "Recover unsaved changes?", false, Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
        d.set_secondary_text("Lunduke Video Editor did not close normally. An autosave of " + name + " from " + r.when +
                             " was found.");
        d.add_button("_Discard", Gtk::RESPONSE_NO);
        d.add_button("_Later", Gtk::RESPONSE_CANCEL);
        d.add_button("_Recover", Gtk::RESPONSE_YES);
        d.set_default_response(Gtk::RESPONSE_YES);
        const int res = d.run();
        d.hide();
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
            hint("Recovered. Save to keep the changes.");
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
    if (fullscreen_) {
        cmd_fullscreen();
        return true;
    }
    if (!opt_.bench_out.empty() || confirm_discard()) {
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
    hint(n ? "Split " + std::to_string(n) + " clip(s) at " + format_time(t, editor_.project.fps())
           : "No clip under the playhead to split");
}

void MainWindow::cmd_delete(bool ripple) {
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
    if (!editor_.edit(on ? "Crossfade" : "Remove crossfade",
                      [=](Project &p) { return p.editable(id) && p.set_transition(id, len) >= 0; }))
        hint("A crossfade needs a clip right before this one on the same track");
}

void MainWindow::cmd_add_text(const std::string &preset) {
    const Micros t = editor_.project.frame_floor(editor_.playhead());
    int new_id = 0;
    editor_.edit("Add text", [&](Project &p) {
        Clip c;
        c.kind = ClipKind::Text;
        c.fit = false;
        c.start = t;
        c.in = 0;
        c.out = 5 * kSecond;
        TextStyle &s = c.text;
        if (preset == "Title card") {
            s.text = "Big Title\nA subtitle";
            s.size = 96;
            s.align = 1;
            s.box = false;
            s.accent = 0;
            s.outline_width = 3;
            s.anim_in = s.anim_out = TextAnim::Fade;
        } else if (preset == "Caption") {
            s.text = "Caption text";
            s.size = 36;
            s.bold = false;
            s.align = 1;
            s.accent = 0;
            s.anim_in = s.anim_out = TextAnim::None;
        } else if (preset == "End slate") {
            s.text = "Thanks for watching\nlunduke.com";
            s.size = 72;
            s.align = 1;
            s.anim_in = TextAnim::SlideUp;
        } else {  // Lower third
            s.text = "Name Here\nTitle or topic";
            s.anim_in = TextAnim::SlideUp;
        }
        c.name = s.text.substr(0, s.text.find('\n'));
        int w = 0, h = 0;
        text_size(s, 1.0, w, h);
        if (preset == "Lower third") {
            c.xf.x = std::round(p.width * 0.06);
            c.xf.y = std::round(p.height * 0.72);
        } else if (preset == "Caption") {
            c.xf.x = std::round((p.width - w) / 2.0);
            c.xf.y = std::round(p.height * 0.94 - h);
        } else {
            c.xf.x = std::round((p.width - w) / 2.0);
            c.xf.y = std::round((p.height - h) / 2.0);
        }
        int track = 0;
        for (const auto &tr : p.tracks)
            if (tr.kind == TrackKind::Overlay && !tr.locked && p.is_free(tr.id, c.start, c.duration())) {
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
    hint(removed ? "Removed " + std::to_string(removed) + " empty track(s)" : "No empty tracks to remove");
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
    const int id = editor_.selected();
    const Micros d = editor_.project.frame_time(std::abs(frames)) * (frames < 0 ? -1 : 1);
    const bool linked = timeline_->linked;
    editor_.edit("Nudge", [=](Project &p) { return p.editable(id) && p.move(id, d, linked); }, "nudge");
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
    editor_.select(clip);
    for (auto *w : context_menu_.get_children())
        context_menu_.remove(*w);
    item(context_menu_, "_Split at Playhead", "split", "s");
    item(context_menu_, "_Delete", "delete", "Delete");
    item(context_menu_, "Ripple Dele_te", "ripple-delete", "<Shift>Delete");
    sep(context_menu_);
    item(context_menu_, "_Link / Unlink Audio", "toggle-link", "<Primary>l");
    item(context_menu_, "Detach _Audio", "detach-audio");
    item(context_menu_, "Add _Crossfade (1 s)", "crossfade");
    item(context_menu_, "_Remove Crossfade", "no-crossfade");
    sep(context_menu_);
    auto *fx = Gtk::manage(new Gtk::MenuItem("_Effects", true));
    fx->set_submenu(*effects_menu());
    context_menu_.append(*fx);
    auto *props = Gtk::manage(new Gtk::MenuItem("_Properties", true));
    props->signal_activate().connect([this, clip] {
        const Clip *c = editor_.project.clip(clip);
        if (c && c->kind == ClipKind::Text)
            inspector_->show_text_tab();
        else
            inspector_->set_current_page(0);
    });
    context_menu_.append(*props);
    context_menu_.show_all();
    if (!context_menu_.get_attach_widget())
        context_menu_.attach_to_widget(*this);
    context_menu_.popup_at_pointer(reinterpret_cast<GdkEvent *>(e));
}

bool MainWindow::on_key_press_event(GdkEventKey *e) {
    const guint mods = e->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK);
    // Typing in a text field gets every key that has no Ctrl.
    if (is_text_widget(get_focus()) && !(mods & GDK_CONTROL_MASK))
        return Gtk::ApplicationWindow::on_key_press_event(e);
    if (fullscreen_ && e->keyval == GDK_KEY_Escape) {
        cmd_fullscreen();
        return true;
    }
    if (!(mods & GDK_CONTROL_MASK)) {
        const bool shift = mods & GDK_SHIFT_MASK, alt = mods & GDK_MOD1_MASK;
        const Micros dur = editor_.project.duration();
        switch (e->keyval) {
        case GDK_KEY_space: preview_->toggle_play(); return true;
        case GDK_KEY_j: case GDK_KEY_J: preview_->shuttle(-1); return true;
        case GDK_KEY_k: case GDK_KEY_K: preview_->shuttle(0); return true;
        case GDK_KEY_l: case GDK_KEY_L: preview_->shuttle(1); return true;
        case GDK_KEY_Left:
            if (alt) cmd_nudge(shift ? -10 : -1); else preview_->step(shift ? -10 : -1);
            return true;
        case GDK_KEY_Right:
            if (alt) cmd_nudge(shift ? 10 : 1); else preview_->step(shift ? 10 : 1);
            return true;
        case GDK_KEY_Home: preview_->seek(0); return true;
        case GDK_KEY_End: preview_->seek(dur); return true;
        case GDK_KEY_Up: case GDK_KEY_Down: {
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
        case GDK_KEY_Delete: case GDK_KEY_BackSpace: cmd_delete(shift); return true;
        case GDK_KEY_i: case GDK_KEY_I: cmd_set_in(true); return true;
        case GDK_KEY_o: case GDK_KEY_O: cmd_set_in(false); return true;
        case GDK_KEY_m: case GDK_KEY_M: cmd_marker(); return true;
        case GDK_KEY_t: case GDK_KEY_T: cmd_add_text("Lower third"); return true;
        case GDK_KEY_n: case GDK_KEY_N: snap_->set_active(!snap_->get_active()); return true;
        case GDK_KEY_v: case GDK_KEY_V: tool_select_->set_active(true); return true;
        case GDK_KEY_c: case GDK_KEY_C: tool_razor_->set_active(true); return true;
        case GDK_KEY_equal: case GDK_KEY_plus: case GDK_KEY_KP_Add: timeline_->set_zoom(timeline_->zoom() * 1.5); return true;
        case GDK_KEY_minus: case GDK_KEY_KP_Subtract: timeline_->set_zoom(timeline_->zoom() / 1.5); return true;
        case GDK_KEY_backslash: timeline_->zoom_to_fit(); return true;
        case GDK_KEY_Escape: editor_.select(0); return true;
        case GDK_KEY_F11: cmd_fullscreen(); return true;
        default: break;
        }
    }
    return Gtk::ApplicationWindow::on_key_press_event(e);
}

void MainWindow::cmd_shortcuts() {
    Gtk::MessageDialog d(*this, "Keyboard shortcuts", false, Gtk::MESSAGE_INFO, Gtk::BUTTONS_CLOSE, true);
    d.set_secondary_text(
        "Space\tPlay / pause\nJ  K  L\tShuttle back / pause / forward (press again for 2\u00d7, 4\u00d7)\n"
        "Left / Right\tOne frame (Shift: 10)\nUp / Down\tPrevious / next edit point\nHome / End\tStart / end\n"
        "Alt+Left / Right\tNudge the selected clip\nS\tSplit at the playhead\nDelete\tDelete clip\n"
        "Shift+Delete\tRipple delete\nV / C\tSelect / razor tool\nN\tSnapping on/off\nM\tMarker\nI / O\tIn / out point\n"
        "T\tAdd text\n= / -  /  \\\tZoom in / out / fit\nCtrl+L\tLink / unlink audio\nCtrl+Z / Shift+Ctrl+Z\tUndo / redo\n"
        "Ctrl+S / O / N\tSave / open / new\nCtrl+I / E\tImport / export\nF11\tFullscreen preview\n\n"
        "Timeline: drag a clip edge to trim (Shift: ripple), Alt+drag moves one half of a linked clip, "
        "Ctrl+wheel zooms, drag the line in an audio clip to set its volume.");
    d.run();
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
        Glib::signal_idle().connect_once([this] { hide(); });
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
