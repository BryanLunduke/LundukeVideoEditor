// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Layout A (Classic), as approved in docs/PROPOSAL.md: media bin on the
// left, preview in the middle, inspector on the right, full-width timeline
// below, menus and a toolbar on top, a status bar at the bottom.

#include "editor.hpp"
#include "ui/export_dialog.hpp"
#include "ui/inspector.hpp"
#include "ui/media_bin.hpp"
#include "ui/preview_panel.hpp"
#include "ui/timeline_view.hpp"

#include <gtkmm.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

struct WindowOptions {
    std::string open;       // project to open at start
    std::string bench_out;  // non-empty: run the scripted GUI bench, then quit
    std::string quality;    // initial preview quality ("" = half)
    bool no_recovery = false;
};

class MainWindow : public Gtk::ApplicationWindow {
public:
    explicit MainWindow(WindowOptions options = {});
    ~MainWindow() override;

    bool open_project(const std::string &path);

protected:
    bool on_key_press_event(GdkEventKey *e) override;
    bool on_delete_event(GdkEventAny *e) override;

private:
    void build_actions();
    void build_menu();
    void build_toolbar();
    void build_timeline_bar();
    Gtk::Menu *effects_menu();
    void add_action(const std::string &name, const sigc::slot<void()> &fn);
    void enable(const std::string &name, bool on);
    void update_title();
    void update_actions();
    void update_status();
    void hint(const std::string &text);
    void rebuild_recent();

    // Commands.
    bool confirm_discard();  // false: the user cancelled
    void cmd_new();
    void cmd_open();
    bool cmd_save();
    bool cmd_save_as();
    void cmd_import();
    void cmd_export();
    void cmd_project_settings();
    void cmd_split();
    void cmd_delete(bool ripple);
    void cmd_toggle_link();
    void cmd_detach_audio();
    void cmd_crossfade(bool on);
    void cmd_add_text(const std::string &preset);
    void cmd_add_track(lve::TrackKind kind);
    void cmd_remove_empty_tracks();
    void cmd_marker();
    void cmd_set_in(bool in);
    void cmd_nudge(int frames);
    void cmd_fullscreen();
    void cmd_shortcuts();
    void cmd_about();
    void import_files(const std::vector<std::string> &files, lve::Micros at, int track, bool place);
    void place_from_bin(const std::string &id);
    void clip_menu(int clip, GdkEventButton *e);
    void check_recovery();
    bool autosave_tick();

    // Bench.
    void bench_step();
    void bench_log(const char *fmt, ...);

    WindowOptions opt_;
    Editor editor_;
    Glib::RefPtr<Gio::SimpleActionGroup> actions_;
    Gtk::Box root_{Gtk::ORIENTATION_VERTICAL};
    Gtk::MenuBar menubar_;
    Gtk::Box toolbar_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Label project_label_;
    Gtk::Paned vertical_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Paned top_left_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Paned top_right_{Gtk::ORIENTATION_HORIZONTAL};
    std::unique_ptr<MediaBin> bin_;
    std::unique_ptr<PreviewPanel> preview_;
    std::unique_ptr<Inspector> inspector_;
    std::unique_ptr<TimelineView> timeline_;
    Gtk::Box timeline_box_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Box timeline_bar_{Gtk::ORIENTATION_HORIZONTAL, 2};
    Gtk::ToggleButton *tool_select_ = nullptr, *tool_razor_ = nullptr, *snap_ = nullptr, *ripple_ = nullptr,
                      *link_ = nullptr;
    Gtk::Scale zoom_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Box status_{Gtk::ORIENTATION_HORIZONTAL, 8};
    Gtk::Label status_left_, status_right_;
    Gtk::Menu recent_menu_;
    Gtk::Menu context_menu_;
    std::unique_ptr<ExportDialog> export_;
    std::unique_ptr<Gtk::Window> fullscreen_;
    sigc::connection autosave_, status_timer_;
    bool syncing_zoom_ = false;
    bool closing_ = false;
    bool panes_set_ = false;

    int bench_phase_ = -1;
    int bench_tick_ = 0;
    long bench_displayed0_ = 0, bench_rendered0_ = 0, bench_skipped0_ = 0;
    std::chrono::steady_clock::time_point bench_t0_{};
    std::vector<double> bench_samples_;
    FILE *bench_file_ = nullptr;
    int bench_clip_ = 0;
    lve::Micros bench_pos0_ = 0;
};
