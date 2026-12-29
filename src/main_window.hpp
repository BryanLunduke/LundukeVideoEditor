// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Layout A (Classic), as approved in docs/PROPOSAL.md: media bin on the
// left, preview in the middle, inspector on the right, full-width timeline
// below, menus and a toolbar on top, a status bar at the bottom.

#include "editor.hpp"
#include "preview/recorder.hpp"
#include "ui/export_dialog.hpp"
#include "ui/scopes_window.hpp"
#include "ui/source_monitor.hpp"
#include "ui/inspector.hpp"
#include "ui/media_bin.hpp"
#include "ui/preview_panel.hpp"
#include "ui/timeline_view.hpp"
#include "ui/widgets.hpp"

#include <gtkmm.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <set>
#include <thread>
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
    Editor &editor() { return editor_; }

protected:
    bool on_key_press_event(GdkEventKey *e) override;
    bool on_delete_event(GdkEventAny *e) override;

private:
    void build_actions();
    void build_menu();
    void build_toolbar();
    void build_timeline_bar();
    void build_overlays();
    void collect_commands(Gtk::MenuShell &shell, const std::string &prefix);
    void show_palette();
    void filter_palette();
    void hide_overlays();
    void show_shortcuts(bool on);
    void show_tour(int step);
    void toast(const std::string &text, const std::string &path = "");
    void set_focus_mode(bool on);
    void set_simple_mode(bool on);
    void apply_interface_mode();
    void apply_compact_layout(int width);
    void fit_default_timeline();
    void apply_default_split();
    void place_vertical_split(int pos);
    void repaint_layout();
    void restore_layout();
    void clamp_panes();
    int last_layout_width_ = 0;
    int last_compact_ = -1;
    int default_top_height(int pane_height);
    void save_layout();
    void reset_divider(Gtk::Paned &p);
    void cmd_sample();
    Gtk::Menu *effects_menu();
    void add_action(const std::string &name, const sigc::slot<void()> &fn);
    void enable(const std::string &name, bool on);
    void update_title();
    void update_actions();
    void update_status();
    void hint(const std::string &text);
    void rebuild_recent();

    // Commands.
    bool confirm_discard();
    bool confirm_quit();  // export running, then unsaved changes
    bool quit_when_exported_ = false;
    Gtk::MenuItem *speed_menu_ = nullptr, *transition_menu_ = nullptr;  // U4  // false: the user cancelled
    void cmd_new();
    void cmd_open();
    bool cmd_save();
    bool cmd_save_as();
    void cmd_import();
    void cmd_export();
    void cmd_export_again();
    void cmd_export_queue();
    void cmd_track_motion();
    void cmd_project_settings();
    void cmd_split();
    void cmd_speed(double speed);
    void cmd_captions_import();
    void cmd_captions_export();
    void cmd_caption_add();
    void cmd_caption_style();
    void cmd_voice_over();
    std::unique_ptr<lve::Recorder> recorder_;
    std::unique_ptr<Gtk::Dialog> vo_dialog_;
    void cmd_freeze();
    void cmd_delete(bool ripple);
    void cmd_close_gap(int track, lve::Micros at);
    void cmd_prev_key();
    void cmd_next_key();
    void cmd_add_key();
    void cmd_delete_key();
    void key_menu(int clip, lve::Micros t, GdkEventButton *e);
    void gap_menu(int track, lve::Micros at, GdkEventButton *e);
    void cmd_toggle_link();
    void cmd_detach_audio();
    void cmd_crossfade(bool on);
    void cmd_transition(lve::TransitionType type, int clip = 0);
    void cmd_add_text(const std::string &preset);
    void cmd_add_adjustment();
    void cmd_sync_sound();  // FW9
    void cmd_export_edit(int kind);  // FW5: 0 EDL, 1 FCPXML, 2 OTIO
    void cmd_import_edl();
    // FW6
    void open_source(const std::string &path, lve::Micros in = -1, lve::Micros out = -1, lve::Micros pos = 0);
    void cmd_source_edit(bool overwrite);
    void cmd_match_frame();
    void cmd_replace_clip();
    // FW8
    void refresh_sequences();
    void open_sequence_ui(int id);
    void cmd_new_sequence(bool duplicate);
    void cmd_rename_sequence();
    void cmd_delete_sequence();
    void cmd_nest_selected();
    void rebuild_nest_menu();
    void cmd_insert_sequence(int id);
    Gtk::ComboBoxText seq_combo_;
    bool seq_updating_ = false;
    std::string seq_key_;
    Gtk::Menu *nest_menu_ = nullptr;
    int saved_bin_w_ = -1, saved_right_w_ = -1;  // pane sizes before the source monitor opened
    void cmd_add_track(lve::TrackKind kind);
    void cmd_remove_empty_tracks();
    void cmd_marker();
    void cmd_set_in(bool in);
    void cmd_nudge(int frames);
    // Clipboard and selection (Ctrl+C, Ctrl+X, Ctrl+V, Ctrl+D, Ctrl+A).
    void cmd_copy(bool cut);
    void cmd_paste();
    void cmd_duplicate();
    void cmd_select_all();
    // Relink missing media: ask for a file's new place, then find the other
    // missing files in the same folder. offer_relink shows the list first.
    void offer_relink(const std::vector<std::string> &missing);
    bool locate_media(const std::string &path);
    void cmd_remove_media(const std::string &path);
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
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    Glib::RefPtr<Gio::SimpleActionGroup> actions_;
    Gtk::Overlay window_overlay_;
    Gtk::Box root_{Gtk::ORIENTATION_VERTICAL};
    Gtk::MenuBar menubar_;
    Gtk::Box toolbar_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::ScrolledWindow toolbar_scroll_;
    Gtk::Label project_label_;
    Gtk::Label saved_chip_;
    Gtk::Box title_box_{Gtk::ORIENTATION_HORIZONTAL, 8};

    // Overlays: command search (Ctrl+K), shortcuts (?), the quick tour and toasts.
    struct Command {
        std::string label, path, accel;
        Gtk::MenuItem *item = nullptr;
    };
    std::vector<Command> commands_;
    Gtk::Box palette_{Gtk::ORIENTATION_VERTICAL, 6};
    Gtk::SearchEntry palette_entry_;
    Gtk::ListBox palette_list_;
    Gtk::Box shortcuts_{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::Box tour_{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::Label tour_title_, tour_text_, tour_step_;
    Gtk::Button *tour_next_ = nullptr;
    int tour_index_ = 0;
    Gtk::Revealer toast_;
    Gtk::Label toast_label_;
    Gtk::Box toast_actions_{Gtk::ORIENTATION_HORIZONTAL, 4};
    std::string toast_path_;
    sigc::connection toast_timer_, layout_timer_;
    bool focus_mode_ = false;
    bool simple_mode_ = false;
    bool applying_mode_ = false;
    Segmented mode_switch_;
    Gtk::MenuItem *seq_top_ = nullptr, *handoff_item_ = nullptr, *import_edl_item_ = nullptr;
    Gtk::MenuItem *sync_item_ = nullptr, *adjust_item_ = nullptr, *colour_item_ = nullptr;
    Gtk::MenuItem *copy_grade_item_ = nullptr, *paste_grade_item_ = nullptr, *reset_grade_item_ = nullptr;
    Gtk::MenuItem *scopes_item_ = nullptr, *zebras_item_ = nullptr, *false_item_ = nullptr;
    Gtk::RadioMenuItem *mode_simple_item_ = nullptr, *mode_advanced_item_ = nullptr;
    Gtk::Button *search_btn_ = nullptr;
    Gtk::Button *export_btn_ = nullptr;
    Gtk::Box toolbar_row_{Gtk::ORIENTATION_HORIZONTAL, 0};
    Gtk::Button export_chip_;
    std::thread sample_thread_;
    std::string sample_result_;
    Glib::Dispatcher sample_done_;
    Gtk::Paned vertical_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Paned top_left_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Paned top_right_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Paned monitors_{Gtk::ORIENTATION_HORIZONTAL};
    std::unique_ptr<SourceMonitor> source_;
    std::unique_ptr<MediaBin> bin_;
    std::unique_ptr<PreviewPanel> preview_;
    std::unique_ptr<Inspector> inspector_;
    Gtk::ScrolledWindow inspector_scroll_;
    Gtk::ScrolledWindow bin_scroll_;
    std::unique_ptr<TimelineView> timeline_;
    Gtk::Box timeline_box_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Box timeline_bar_{Gtk::ORIENTATION_HORIZONTAL, 2};
    Gtk::ScrolledWindow timeline_bar_scroll_;
    Gtk::ToggleButton *tool_trim_ = nullptr;
    Gtk::Popover trim_pop_;
    Gtk::Entry trim_entry_;
    Gtk::Label trim_what_;
    void open_trim_entry(const std::string &start);
    void set_tool(TimelineView::Tool t);
    Gtk::ToggleButton *tool_select_ = nullptr, *tool_razor_ = nullptr, *snap_ = nullptr, *ripple_ = nullptr,
                      *link_ = nullptr;
    Gtk::Scale zoom_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Box status_{Gtk::ORIENTATION_HORIZONTAL, 8};
    Gtk::Label status_left_, status_right_;
    Gtk::Menu recent_menu_;
    Gtk::Menu context_menu_;
    int gap_track_ = 0;
    lve::Micros gap_at_ = 0;
    int key_menu_clip_ = 0;
    lve::Micros key_menu_time_ = 0;
    std::unique_ptr<ExportDialog> export_;
    std::unique_ptr<ScopesWindow> scopes_;
    void cmd_scopes();
    void set_proxy_size(int divisor);
    std::set<std::string> prioritized_;
    std::set<std::string> visible_media_;
    void prioritize_analysis();
    std::unique_ptr<Gtk::Window> fullscreen_;
    sigc::connection autosave_, status_timer_;
    bool syncing_zoom_ = false;
    bool closing_ = false;
    bool panes_set_ = false;
    // Fresh launch with no saved divider: keep the default split as the
    // window is resized, until the user drags the timeline divider.
    bool use_default_split_ = false;
    sigc::connection layout_paint_timer_;

    int bench_phase_ = -1;
    int bench_tick_ = 0;
    long bench_displayed0_ = 0, bench_rendered0_ = 0, bench_skipped0_ = 0;
    std::chrono::steady_clock::time_point bench_t0_{};
    std::vector<double> bench_samples_;
    FILE *bench_file_ = nullptr;
    int bench_clip_ = 0;
    lve::Micros bench_pos0_ = 0;
};
