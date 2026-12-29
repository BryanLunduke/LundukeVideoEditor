// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The open project and everything around it that is not a widget: undo,
// the selection, the playhead, the file name, autosave, recent files and
// the background media analyzer. Widgets read it and change the project
// only through edit(), so every change is undoable and announced once.

#include "engine/analyzer.hpp"
#include "engine/history.hpp"
#include "engine/timeline.hpp"

#include <glibmm.h>
#include <sigc++/sigc++.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

class Editor {
public:
    Editor();
    ~Editor();

    lve::Project project;
    // Held while the project changes; the preview threads copy under it.
    std::mutex mutex;
    lve::History history;
    lve::Analyzer analyzer;

    // Change the project. `fn` returns false if it did nothing; the undo
    // step is then dropped. Returns what fn returned.
    // With a merge key, quick repeats of the same edit (typing, spin buttons)
    // share one undo step.
    bool edit(const std::string &label, const std::function<bool(lve::Project &)> &fn,
              const std::string &merge = "");
    // A drag is one undo step: begin, many updates, end.
    void begin_drag(const std::string &label);
    bool drag(const std::function<bool(lve::Project &)> &fn);
    void end_drag();
    // Esc during a drag: put the project back exactly as it was when the
    // drag began, with no undo step. Changes made while the button is still
    // held are ignored until the pointer gesture ends (end_drag).
    bool cancel_drag();
    bool dragging() const { return dragging_; }
    // True from cancel_drag() until the pointer gesture ends.
    bool drag_cancelled() const { return drag_cancelled_; }
    // A live change while a slider moves (one undo step per gesture is made
    // by begin_drag/end_drag around it).
    void undo();
    void redo();
    // FW8: show another sequence on the timeline. Not an undo step (undo
    // and redo keep the sequence that is showing), and a saved project
    // stays saved.
    bool switch_sequence(int id);

    // Selection: one or more clips (linked partners follow them). The
    // primary clip (the last one clicked) is the one the inspector shows.
    int selected() const { return selected_; }
    const std::vector<int> &selection() const { return selection_; }
    bool is_selected(int clip_id) const;
    void select(int clip_id);
    // Ctrl-click: add or take away one clip.
    void toggle_select(int clip_id);
    // A whole set (Shift-click range, drag box, paste). `primary` 0 = the last.
    void select_set(const std::vector<int> &ids, int primary = 0);
    // The clipboard: clips copied or cut with Ctrl+C / Ctrl+X.
    lve::ClipBundle clipboard;
    lve::Micros playhead() const { return playhead_; }
    void set_playhead(lve::Micros t, bool from_preview = false);

    // Files.
    const std::string &path() const { return path_; }
    std::string display_name() const;
    bool dirty() const { return project.revision() != saved_revision_; }
    bool load(const std::string &path, std::string *error, std::vector<std::string> *missing,
              bool remember = true);
    // After loading an autosave: the work belongs to `original` ("" =
    // untitled) and is unsaved.
    void adopt_recovery(const std::string &original);
    bool save(const std::string &path, std::string *error);
    // Another live editor process has this project open.
    bool other_instance_has_project() const { return other_instance_; }
    void reset();  // a new, empty project
    // Import a media file into the bin (and the analyzer). False with a reason.
    bool import(const std::string &path, std::string *error);
    // Round 2: probe on a worker; the bin shows a placeholder until ready.
    // `done` is called on the GUI thread with ok and an error string.
    void import_async(const std::string &path, const std::function<void(bool, std::string)> &done = {});
    // Round 6A: several files at once share one placeholder pass and one undo step.
    void import_async_many(const std::vector<std::string> &paths,
                           const std::function<void(const std::string &, bool, std::string)> &done = {});
    void cancel_imports();
    bool import_pending() const { return import_jobs_.load() > 0 || import_unapplied_.load() > 0; }
    int import_workers() const { return int(import_workers_.size()); }
    int last_import_batch() const { return last_import_batch_; }
    // Put a bin item on the timeline at t. Returns the new (video) clip id.
    int place(const std::string &path, lve::Micros t, int track_hint = 0);

    // Autosave: a copy every minute while there are unsaved changes, so a
    // crash loses at most a minute. Removed on a clean close.
    // Round 2: XML serialization runs off the GTK thread.
    bool autosave();
    void wait_autosave();
    void remove_autosave();
    std::string autosave_time() const { return autosave_time_; }
    struct Recovery {
        std::string autosave;  // the file to load
        std::string original;  // the project it belonged to ("" = untitled)
        std::string when;
    };
    static std::vector<Recovery> find_recoveries();
    static void discard_recovery(const Recovery &r);

    std::vector<std::string> recent() const;
    void add_recent(const std::string &path);

    // Signals (GUI thread).
    sigc::signal<void()> signal_changed;    // project contents
    sigc::signal<void()> signal_selection;  // selected clip
    sigc::signal<void(bool)> signal_playhead;  // bool: set by the preview while playing
    sigc::signal<void()> signal_file;       // path or dirty state
    sigc::signal<void()> signal_media;      // analyzer results (thumbnails, proxies)
    sigc::signal<void(lve::MediaUpdate)> signal_media_update;  // what changed, which files

    void notify_changed();
    // Colour / conform renders that need the preview to reopen decoders.
    void notify_media_reload(const std::string &path = {});
    // Tests: deliver any coalesced analyzer notices now.
    void flush_media();

    // Tests only: treat the project as it is now as saved.
    void mark_saved_for_test() { saved_revision_ = project.revision(); }

private:
    void on_analyzed();
    bool flush_media_timeout();
    void queue_placeholder_notify();
    bool flush_placeholder_notify();
    void start_import_pool();
    void import_worker();
    void enqueue_probe(const std::string &probe_path, const std::string &probe_key);
    bool flush_imports_timeout();
    std::string autosave_file() const;

    void prune_selection();
    void follow_restored();
    int selected_ = 0;
    std::vector<int> selection_;
    lve::Micros playhead_ = 0;
    std::string path_;
    void remember_disk_stamp(const std::string &path);
    bool disk_changed_since_stamp(const std::string &path) const;
    void take_project_lock(const std::string &path);
    void release_project_lock();
    std::string lock_path_;
    bool other_instance_ = false;
    bool stamp_valid_ = false;
    dev_t stamp_dev_ = 0;
    ino_t stamp_ino_ = 0;
    off_t stamp_size_ = 0;
    time_t stamp_mtime_ = 0;
    long stamp_mtime_nsec_ = 0;
    std::uint64_t saved_revision_ = 0;
    std::uint64_t autosaved_revision_ = 0;
    std::string autosave_time_;
    std::string session_id_;
    bool dragging_ = false;
    std::string merge_key_;
    std::size_t merge_size_ = 0;
    gint64 merge_time_ = 0;
    lve::History::TrackSnap drag_before_;
    lve::History::TrackSnap edit_snap_;
    std::string drag_label_;
    bool drag_changed_ = false;
    bool drag_cancelled_ = false;
    Glib::Dispatcher analyzed_;
    Glib::Dispatcher imported_;
    Glib::Dispatcher autosaved_;
    void on_imported();
    void on_autosaved();
    struct ImportDone {
        std::string path;
        bool ok = false;
        std::string error;
        lve::MediaItem item;
        std::function<void(bool, std::string)> done;
        std::uint64_t gen = 0;
    };
    void apply_imported(std::vector<ImportDone> done);
    struct ProbeJob {
        std::string path;
        std::string key;
        std::uint64_t gen = 0;
    };
    std::mutex import_mutex_;
    std::vector<ImportDone> import_done_;
    std::deque<ProbeJob> import_queue_;
    std::condition_variable import_cv_;
    std::map<std::string, std::vector<std::function<void(bool, std::string)>>> import_waiters_;
    std::set<std::string> active_import_probes_;  // paths whose probe is queued or running
    std::set<std::string> load_pending_;          // pending stubs that came from the opened file
    std::atomic<int> import_jobs_{0};
    std::atomic<int> import_unapplied_{0};
    std::atomic<std::uint64_t> import_gen_{1};
    std::vector<std::thread> import_workers_;
    bool import_quit_ = false;
    int last_import_batch_ = 0;
    bool import_batch_was_clean_ = true;
    sigc::connection media_flush_;
    sigc::connection import_flush_;
    sigc::connection placeholder_flush_;
    std::mutex analyzed_mutex_;
    std::map<std::string, unsigned> analyzed_pending_;
    bool placeholder_pending_ = false;
    std::thread autosave_thread_;
    std::atomic<bool> autosave_busy_{false};
    std::mutex autosave_mutex_;
    std::string autosave_error_;
    std::uint64_t autosave_wrote_ = 0;
    bool autosave_ok_ = false;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
