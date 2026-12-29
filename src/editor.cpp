// SPDX-License-Identifier: GPL-3.0-or-later

#include "editor.hpp"

#include "engine/media.hpp"
#include "engine/project_io.hpp"
#include "engine/stabilize.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <thread>

using namespace lve;

namespace {

std::string config_dir() {
    const std::string d = std::string(g_get_user_config_dir()) + "/lunduke-video-editor";
    g_mkdir_with_parents(d.c_str(), 0700);
    return d;
}

std::string now_label() {
    char buf[64];
    std::time_t t = std::time(nullptr);
    std::strftime(buf, sizeof buf, "%-I:%M %p", std::localtime(&t));
    return buf;
}

std::string canonical_media_path(const std::string &path) {
    gchar *c = g_canonicalize_filename(path.c_str(), nullptr);
    std::string out = c ? c : path;
    g_free(c);
    return out;
}

}  // namespace

Editor::Editor() {
    char id[64];
    std::snprintf(id, sizeof id, "%d-%ld", int(getpid()), long(std::time(nullptr)));
    session_id_ = id;
    analyzer.set_notify([this](const AnalyzeNotice &n) {
        {
            std::lock_guard<std::mutex> lock(analyzed_mutex_);
            analyzed_pending_[n.path] |= n.what;
        }
        analyzed_.emit();
    });
    stabilize_set_notify([this](const std::string &path) {
        {
            std::lock_guard<std::mutex> lock(analyzed_mutex_);
            analyzed_pending_[path] |= AnalyzeStabilize;
        }
        analyzed_.emit();
    });
    flow_set_notify([this](const std::string &path) {
        {
            std::lock_guard<std::mutex> lock(analyzed_mutex_);
            analyzed_pending_[path] |= AnalyzeConform;
        }
        analyzed_.emit();
    });
    analyzed_.connect(sigc::mem_fun(*this, &Editor::on_analyzed));
    imported_.connect(sigc::mem_fun(*this, &Editor::on_imported));
    autosaved_.connect(sigc::mem_fun(*this, &Editor::on_autosaved));
    start_import_pool();
    reset();
}

Editor::~Editor() {
    if (alive_)
        *alive_ = false;
    release_project_lock();
    analyzer.set_notify(nullptr);
    stabilize_set_notify(nullptr);
    flow_set_notify(nullptr);
    stabilize_cancel_all();
    flow_cancel_all();
    media_flush_.disconnect();
    import_flush_.disconnect();
    placeholder_flush_.disconnect();
    cancel_imports();
    {
        std::lock_guard<std::mutex> lock(import_mutex_);
        import_quit_ = true;
    }
    import_cv_.notify_all();
    for (auto &th : import_workers_)
        if (th.joinable())
            th.join();
    wait_autosave();
}

void Editor::on_analyzed() {
    if (!media_flush_.connected())
        media_flush_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &Editor::flush_media_timeout), 24);
}

bool Editor::flush_media_timeout() {
    flush_media();
    return false;
}

void Editor::flush_media() {
    media_flush_.disconnect();
    MediaUpdate u;
    {
        std::lock_guard<std::mutex> lock(analyzed_mutex_);
        for (auto &kv : analyzed_pending_) {
            u.what |= kv.second;
            u.paths.push_back(kv.first);
        }
        analyzed_pending_.clear();
    }
    if (!u.what && u.paths.empty())
        return;
    signal_media_update.emit(u);
    signal_media.emit();
}

void Editor::notify_media_reload(const std::string &path) {
    MediaUpdate u;
    u.what = AnalyzeReload | AnalyzeConform | AnalyzeProxy;
    if (!path.empty())
        u.paths.push_back(path);
    signal_media_update.emit(u);
    signal_media.emit();
}

void Editor::queue_placeholder_notify() {
    placeholder_pending_ = true;
    if (!placeholder_flush_.connected())
        placeholder_flush_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &Editor::flush_placeholder_notify), 16);
}

bool Editor::flush_placeholder_notify() {
    placeholder_flush_.disconnect();
    if (placeholder_pending_) {
        placeholder_pending_ = false;
        notify_changed();
    }
    return false;
}

void Editor::notify_changed() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        stabilize_sync_project(project);
        flow_sync_project(project);
    }
    signal_changed.emit();
    signal_file.emit();
}

bool Editor::edit(const std::string &label, const std::function<bool(Project &)> &fn, const std::string &merge) {
    if (drag_cancelled_)
        return false;
    if (dragging_)
        return drag(fn);
    History::TrackSnap before = History::snapshot_tracks(project, edit_snap_.tracks.empty() ? nullptr : &edit_snap_);
    bool ok;
    {
        std::lock_guard<std::mutex> lock(mutex);
        ok = fn(project);
        if (ok)
            project.touch();
    }
    if (!ok) {
        // Make sure a failed edit left nothing half done.
        std::lock_guard<std::mutex> lock(mutex);
        History::restore_tracks(project, before);
        return false;
    }
    const gint64 now = g_get_monotonic_time();
    const bool merged = !merge.empty() && merge == merge_key_ && history.undo_size() == merge_size_ &&
                        !history.can_redo() && now - merge_time_ < 2 * G_USEC_PER_SEC;
    if (!merged)
        history.checkpoint(before, label);
    edit_snap_ = History::snapshot_tracks(project, &before);
    merge_key_ = merge;
    merge_size_ = history.undo_size();
    merge_time_ = now;
    prune_selection();
    notify_changed();
    return true;
}

void Editor::begin_drag(const std::string &label) {
    if (dragging_)
        end_drag();
    drag_cancelled_ = false;
    dragging_ = true;
    drag_before_ = History::snapshot_tracks(project);
    drag_label_ = label;
    drag_changed_ = false;
}

bool Editor::cancel_drag() {
    if (!dragging_)
        return false;
    dragging_ = false;
    drag_cancelled_ = true;
    if (drag_changed_) {
        std::lock_guard<std::mutex> lock(mutex);
        // The snapshot still has the revision from before the drag. Give it a
        // new one so the preview and caches redraw, and keep the saved
        // revision in step if the project was saved as it was then.
        const std::uint64_t was = drag_before_.shell.revision();
        History::restore_tracks(project, drag_before_);
        project.touch();
        if (saved_revision_ == was)
            saved_revision_ = project.revision();
        if (autosaved_revision_ == was)
            autosaved_revision_ = project.revision();
    }
    drag_changed_ = false;
    selection_.erase(std::remove_if(selection_.begin(), selection_.end(), [this](int id) { return !project.clip(id); }),
                     selection_.end());
    if (selected_ && !project.clip(selected_))
        selected_ = selection_.empty() ? 0 : selection_.back();
    signal_selection.emit();
    notify_changed();
    return true;
}

bool Editor::drag(const std::function<bool(Project &)> &fn) {
    if (drag_cancelled_)
        return false;
    bool ok;
    {
        std::lock_guard<std::mutex> lock(mutex);
        ok = fn(project);
        if (ok)
            project.touch();
    }
    if (ok) {
        drag_changed_ = true;
        notify_changed();
    }
    return ok;
}

void Editor::end_drag() {
    if (drag_cancelled_) {
        // The button release that ends a cancelled drag can still move a
        // slider to the pointer. Keep ignoring changes until this event is
        // fully handled.
        auto alive = alive_;
        Glib::signal_idle().connect_once([this, alive] {
            if (alive && *alive)
                drag_cancelled_ = false;
        });
    }
    if (!dragging_)
        return;
    dragging_ = false;
    const bool changed = drag_changed_;
    if (changed) {
        Project before;
        History::restore_tracks(before, drag_before_);
        history.checkpoint(before, drag_label_);
    }
    drag_changed_ = false;
    // The undo step only exists now, after the last update of the drag:
    // tell the window so Undo is enabled right away.
    if (changed)
        signal_file.emit();
}

// U5: undo or redo back to the state that was saved (or autosaved) is
// clean again. The snapshot gets a fresh revision when restored, so move the
// saved revision along with it.
void Editor::follow_restored() {
    const std::uint64_t was = history.restored_revision();
    if (was == 0)
        return;
    if (saved_revision_ == was)
        saved_revision_ = project.revision();
    if (autosaved_revision_ == was)
        autosaved_revision_ = project.revision();
}

void Editor::undo() {
    if (dragging_)
        end_drag();
    bool ok;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const int view = project.sequence_id;
        ok = history.undo(project);
        if (ok)
            follow_restored();
        // Switching sequences isn't an edit: stay on the one showing.
        if (ok && project.sequence_id != view) {
            const auto ids = project.sequence_ids();
            if (std::find(ids.begin(), ids.end(), view) != ids.end())
                project.open_sequence(view);
        }
    }
    if (!ok)
        return;
    selection_.erase(std::remove_if(selection_.begin(), selection_.end(), [this](int id) { return !project.clip(id); }),
                     selection_.end());
    if (selected_ && !project.clip(selected_))
        selected_ = selection_.empty() ? 0 : selection_.back();
    signal_selection.emit();
    notify_changed();
}

void Editor::redo() {
    if (dragging_)
        end_drag();
    bool ok;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const int view = project.sequence_id;
        ok = history.redo(project);
        if (ok)
            follow_restored();
        // Switching sequences isn't an edit: stay on the one showing.
        if (ok && project.sequence_id != view) {
            const auto ids = project.sequence_ids();
            if (std::find(ids.begin(), ids.end(), view) != ids.end())
                project.open_sequence(view);
        }
    }
    if (!ok)
        return;
    selection_.erase(std::remove_if(selection_.begin(), selection_.end(), [this](int id) { return !project.clip(id); }),
                     selection_.end());
    if (selected_ && !project.clip(selected_))
        selected_ = selection_.empty() ? 0 : selection_.back();
    signal_selection.emit();
    notify_changed();
}

bool Editor::switch_sequence(int id) {
    if (dragging_)
        end_drag();
    if (id == project.sequence_id)
        return true;
    const bool clean = !dirty();
    bool ok;
    {
        std::lock_guard<std::mutex> lock(mutex);
        ok = project.open_sequence(id);
    }
    if (!ok)
        return false;
    if (clean)
        saved_revision_ = project.revision();
    merge_key_.clear();
    selection_.clear();
    selected_ = 0;
    signal_selection.emit();
    notify_changed();
    return true;
}

void Editor::prune_selection() {
    const std::size_t n = selection_.size();
    const int was = selected_;
    selection_.erase(std::remove_if(selection_.begin(), selection_.end(), [this](int id) { return !project.clip(id); }),
                     selection_.end());
    if (selected_ && !project.clip(selected_))
        selected_ = selection_.empty() ? 0 : selection_.back();
    if (n != selection_.size() || was != selected_)
        signal_selection.emit();
}

bool Editor::is_selected(int clip_id) const {
    return clip_id && std::find(selection_.begin(), selection_.end(), clip_id) != selection_.end();
}

void Editor::select(int clip_id) {
    if (clip_id == selected_ && selection_.size() == (clip_id ? 1u : 0u))
        return;
    selected_ = project.clip(clip_id) ? clip_id : 0;
    selection_.clear();
    if (selected_)
        selection_.push_back(selected_);
    signal_selection.emit();
}

void Editor::toggle_select(int clip_id) {
    if (!project.clip(clip_id))
        return;
    auto it = std::find(selection_.begin(), selection_.end(), clip_id);
    if (it != selection_.end()) {
        selection_.erase(it);
        if (selected_ == clip_id)
            selected_ = selection_.empty() ? 0 : selection_.back();
    } else {
        selection_.push_back(clip_id);
        selected_ = clip_id;
    }
    signal_selection.emit();
}

void Editor::select_set(const std::vector<int> &ids, int primary) {
    selection_.clear();
    for (int id : ids)
        if (project.clip(id) && !is_selected(id))
            selection_.push_back(id);
    if (primary && is_selected(primary))
        selected_ = primary;
    else
        selected_ = selection_.empty() ? 0 : selection_.back();
    signal_selection.emit();
}

void Editor::set_playhead(Micros t, bool from_preview) {
    t = std::max<Micros>(0, t);
    if (t == playhead_)
        return;
    playhead_ = t;
    signal_playhead.emit(from_preview);
}

std::string Editor::display_name() const {
    if (path_.empty())
        return "Untitled";
    gchar *b = g_path_get_basename(path_.c_str());
    std::string s = b;
    g_free(b);
    return s;
}

void Editor::reset() {
    stabilize_cancel_all();
    flow_cancel_all();
    remove_autosave();
    {
        std::lock_guard<std::mutex> lock(mutex);
        project = Project();
        project.add_track(TrackKind::Video, "Video 1");
        project.add_track(TrackKind::Video, "Video 2");
        project.add_track(TrackKind::Overlay, "Titles");
        project.add_track(TrackKind::Audio, "Audio 1");
        project.add_track(TrackKind::Audio, "Audio 2");
        project.touch();
    }
    history.clear();
    release_project_lock();
    path_.clear();
    stamp_valid_ = false;
    other_instance_ = false;
    selected_ = 0;
    selection_.clear();
    playhead_ = 0;
    saved_revision_ = project.revision();
    autosaved_revision_ = saved_revision_;
    autosave_time_.clear();
    signal_selection.emit();
    signal_playhead.emit(false);
    notify_changed();
}

bool Editor::load(const std::string &path, std::string *error, std::vector<std::string> *missing, bool remember) {
    Project p;
    if (!load_project(path, p, error, missing))
        return false;
    stabilize_cancel_all();
    flow_cancel_all();
    remove_autosave();
    {
        std::lock_guard<std::mutex> lock(mutex);
        project = std::move(p);
    }
    history.clear();
    path_ = path;
    remember_disk_stamp(path);
    take_project_lock(path);
    selected_ = 0;
    selection_.clear();
    playhead_ = 0;
    saved_revision_ = project.revision();
    autosaved_revision_ = saved_revision_;
    autosave_time_.clear();
    load_pending_.clear();
    for (const auto &m : project.media) {
        if (m.pending) {
            load_pending_.insert(m.path);
            import_async(m.path);
        } else if (g_file_test(m.path.c_str(), G_FILE_TEST_EXISTS))
            analyzer.add_async_cache(m);
    }
    if (remember)
        add_recent(path);
    signal_selection.emit();
    signal_playhead.emit(false);
    notify_changed();
    return true;
}

void Editor::adopt_recovery(const std::string &original) {
    path_ = original;
    if (!original.empty()) {
        remember_disk_stamp(original);
        take_project_lock(original);
    }
    saved_revision_ = 0;  // dirty
    autosaved_revision_ = 0;
    signal_file.emit();
}

bool Editor::save(const std::string &path, std::string *error) {
    Project copy;
    {
        std::lock_guard<std::mutex> lock(mutex);
        copy = project;
    }
    if (!path.empty() && path == path_ && disk_changed_since_stamp(path)) {
        if (error)
            *error = "This project was changed on disk since it was opened. Use Save As to keep both copies, or reopen to load the other changes.";
        return false;
    }
    if (!save_project(copy, path, error))
        return false;
    // The old autosave belonged to the old name.
    remove_autosave();
    path_ = path;
    remember_disk_stamp(path);
    take_project_lock(path);
    saved_revision_ = copy.revision();
    merge_key_.clear();  // the next edit is its own undo step back to here
    add_recent(path);
    signal_file.emit();
    return true;
}

bool Editor::import(const std::string &path, std::string *error) {
    if (const MediaItem *have = project.media_item(path)) {
        if (!have->pending)
            return true;  // already in the bin
    }
    MediaItem m;
    if (!probe_media(path, m, error))
        return false;
    edit("Import " + m.name, [&](Project &p) {
        // The first video sets the project's size and rate, while the
        // timeline is empty. Part of the same undo step.
        bool first = m.type == MediaType::Video && m.width > 0 && p.duration() == 0;
        for (const auto &x : p.media)
            first &= x.type != MediaType::Video;
        p.add_media(m);
        if (first) {
            p.width = std::clamp(m.width & ~1, 16, 8192);
            p.height = std::clamp(m.height & ~1, 16, 8192);
            if (m.fps > 1 && m.fps <= 120) {
                AVRational r = av_d2q(m.fps, 1001000);
                p.fps_num = r.num;
                p.fps_den = r.den;
            }
        }
        return true;
    });
    analyzer.add(m);
    return true;
}

void Editor::start_import_pool() {
    const unsigned hc = std::max(1u, std::thread::hardware_concurrency());
    const int n = int(std::clamp(hc, 4u, 6u));
    for (int i = 0; i < n; ++i)
        import_workers_.emplace_back([this] { import_worker(); });
}

void Editor::import_worker() {
    for (;;) {
        ProbeJob job;
        {
            std::unique_lock<std::mutex> lock(import_mutex_);
            import_cv_.wait(lock, [&] { return import_quit_ || !import_queue_.empty(); });
            if (import_quit_ && import_queue_.empty())
                return;
            if (import_queue_.empty())
                continue;
            job = std::move(import_queue_.front());
            import_queue_.pop_front();
        }
        ImportDone r;
        r.path = job.path;
        r.gen = job.gen;
        r.ok = probe_media(job.path, r.item, &r.error);
        {
            std::lock_guard<std::mutex> lock(import_mutex_);
            import_done_.push_back(std::move(r));
            ++import_unapplied_;
            active_import_probes_.erase(job.key);
        }
        if (!import_quit_)
            imported_.emit();
        --import_jobs_;
    }
}

void Editor::enqueue_probe(const std::string &probe_path, const std::string &probe_key) {
    ProbeJob job;
    job.path = probe_path;
    job.key = probe_key;
    job.gen = import_gen_.load();
    ++import_jobs_;
    {
        std::lock_guard<std::mutex> lock(import_mutex_);
        import_queue_.push_back(std::move(job));
    }
    import_cv_.notify_one();
}

void Editor::import_async(const std::string &path, const std::function<void(bool, std::string)> &done) {
    import_async_many({path}, done ? [done](const std::string &, bool ok, std::string err) { done(ok, std::move(err)); }
                                   : std::function<void(const std::string &, bool, std::string)>{});
}

void Editor::import_async_many(const std::vector<std::string> &paths,
                               const std::function<void(const std::string &, bool, std::string)> &done) {
    bool added = false;
    if (!import_pending())
        import_batch_was_clean_ = !dirty();
    for (const auto &path : paths) {
        const std::string canon = canonical_media_path(path);
        const MediaItem *have = project.media_item(path);
        if (!have)
            have = project.media_item(canon);
        if (!have) {
            for (const auto &m : project.media)
                if (canonical_media_path(m.path) == canon) {
                    have = &m;
                    break;
                }
        }
        auto wrap = [done, path](bool ok, std::string err) {
            if (done)
                done(path, ok, std::move(err));
        };
        if (have && !have->pending) {
            wrap(true, {});
            continue;
        }
        const std::string probe_path = have ? have->path : path;
        const std::string probe_key = canonical_media_path(probe_path);
        bool already = false;
        {
            std::lock_guard<std::mutex> lock(import_mutex_);
            if (active_import_probes_.count(probe_key)) {
                if (done)
                    import_waiters_[probe_path].push_back(wrap);
                already = true;
            } else {
                active_import_probes_.insert(probe_key);
                if (done)
                    import_waiters_[probe_path].push_back(wrap);
            }
        }
        if (already)
            continue;
        if (!have) {
            MediaItem stub;
            stub.path = path;
            auto slash = path.rfind('/');
            stub.name = slash == std::string::npos ? path : path.substr(slash + 1);
            stub.pending = true;
            stub.codecs = "Reading…";
            {
                std::lock_guard<std::mutex> lock(mutex);
                project.add_media(stub);
                project.touch();
            }
            added = true;
        }
        enqueue_probe(probe_path, probe_key);
    }
    if (added)
        queue_placeholder_notify();
}

void Editor::cancel_imports() {
    ++import_gen_;
    // Leave worker probes to finish; their results are ignored.
}

void Editor::on_imported() {
    if (!import_flush_.connected())
        import_flush_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &Editor::flush_imports_timeout), 40);
}

bool Editor::flush_imports_timeout() {
    std::vector<ImportDone> done;
    {
        std::lock_guard<std::mutex> lock(import_mutex_);
        done.swap(import_done_);
    }
    apply_imported(std::move(done));
    import_unapplied_ = 0;
    import_flush_.disconnect();
    return false;
}

void Editor::apply_imported(std::vector<ImportDone> done) {
    auto take_waiters = [&](const std::string &path) {
        std::vector<std::function<void(bool, std::string)>> cbs;
        std::lock_guard<std::mutex> lock(import_mutex_);
        auto it = import_waiters_.find(path);
        if (it != import_waiters_.end()) {
            cbs.swap(it->second);
            import_waiters_.erase(it);
        }
        return cbs;
    };
    std::vector<ImportDone> ok_items;
    std::vector<std::pair<ImportDone, std::vector<std::function<void(bool, std::string)>>>> failed;
    std::vector<std::pair<ImportDone, std::vector<std::function<void(bool, std::string)>>>> succeeded;
    for (auto &r : done) {
        auto cbs = take_waiters(r.path);
        if (r.done)
            cbs.push_back(r.done);
        if (r.gen != import_gen_.load())
            continue;
        bool had_pending = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const auto &m : project.media)
                if (m.path == r.path && m.pending)
                    had_pending = true;
        }
        if (!had_pending) {
            for (auto &cb : cbs)
                if (cb)
                    cb(false, {});
            continue;
        }
        if (!r.ok) {
            failed.push_back({std::move(r), std::move(cbs)});
            continue;
        }
        succeeded.push_back({std::move(r), std::move(cbs)});
        ok_items.push_back(succeeded.back().first);
    }
    if (!failed.empty()) {
        // Drop the pending stub without an undo step. A failed import is not
        // a project edit: a clean saved project stays clean.
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const auto &f : failed) {
                project.media.erase(std::remove_if(project.media.begin(), project.media.end(),
                                                   [&](const MediaItem &m) { return m.path == f.first.path && m.pending; }),
                                    project.media.end());
            }
            if (ok_items.empty() && import_batch_was_clean_) {
                // The pending stub was never a saved edit. Restore the
                // revision the clean project had before the import started.
                project.restore_revision(saved_revision_);
                autosaved_revision_ = saved_revision_;
            } else if (ok_items.empty()) {
                project.touch();
            }
        }
        notify_changed();
        for (auto &f : failed)
            for (auto &cb : f.second)
                if (cb)
                    cb(false, f.first.error);
    }
    if (ok_items.empty())
        return;
    last_import_batch_ = int(ok_items.size());
    bool load_refresh = !load_pending_.empty();
    for (const auto &r : ok_items)
        load_refresh &= load_pending_.count(r.path) > 0;
    if (load_refresh) {
        // Completing a probe for media that was already in the opened file
        // updates the stub in place: no undo step, and a clean project stays
        // clean.
        {
            std::lock_guard<std::mutex> lock(mutex);
            const bool was_clean = !dirty();
            for (auto &r : ok_items) {
                MediaItem item = r.item;
                item.pending = false;
                for (auto &m : project.media) {
                    if (m.path == r.path || m.path == item.path) {
                        const int folder = m.folder, label = m.label;
                        const bool favorite = m.favorite;
                        const Micros added = m.added;
                        m = item;
                        m.folder = folder;
                        m.label = label;
                        m.favorite = favorite;
                        m.added = added;
                        break;
                    }
                }
                load_pending_.erase(r.path);
            }
            project.touch();
            if (was_clean) {
                saved_revision_ = project.revision();
                autosaved_revision_ = saved_revision_;
            }
        }
        notify_changed();
        for (auto &s : succeeded) {
            MediaItem item = s.first.item;
            item.pending = false;
            analyzer.add(item);
            for (auto &cb : s.second)
                if (cb)
                    cb(true, {});
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto &r : ok_items)
            project.media.erase(std::remove_if(project.media.begin(), project.media.end(),
                                               [&](const MediaItem &m) { return m.path == r.path && m.pending; }),
                                project.media.end());
    }
    const std::string label =
        ok_items.size() == 1 ? "Import " + ok_items.front().item.name
                             : "Import " + std::to_string(ok_items.size()) + " files";
    edit(label, [&](Project &p) {
        for (auto &r : ok_items) {
            MediaItem item = r.item;
            item.pending = false;
            bool first = item.type == MediaType::Video && item.width > 0 && p.duration() == 0;
            for (const auto &x : p.media)
                first &= x.type != MediaType::Video;
            p.add_media(item);
            if (first) {
                p.width = std::clamp(item.width & ~1, 16, 8192);
                p.height = std::clamp(item.height & ~1, 16, 8192);
                if (item.fps > 1 && item.fps <= 120) {
                    AVRational rr = av_d2q(item.fps, 1001000);
                    p.fps_num = rr.num;
                    p.fps_den = rr.den;
                }
            }
        }
        return true;
    });
    for (auto &s : succeeded) {
        MediaItem item = s.first.item;
        item.pending = false;
        analyzer.add(item);
        for (auto &cb : s.second)
            if (cb)
                cb(true, {});
    }
}

int Editor::place(const std::string &path, Micros t, int track_hint) {
    const MediaItem *mi = project.media_item(path);
    if (!mi || mi->pending)
        return 0;
    const MediaItem m = *mi;
    int result = 0;
    edit("Add " + m.name, [&](Project &p) {
        const Micros len = m.type == MediaType::Image ? 5 * kSecond : m.duration;
        if (len <= 0)
            return false;
        // Picture tracks to try: the hint first, then V1.., then a new one.
        auto pick = [&](bool audio, Micros start, Micros dur, int hint) -> int {
            if (hint) {
                const Track *h = p.track(hint);
                if (h && (h->kind == TrackKind::Audio) == audio && !h->locked && p.is_free(hint, start, dur))
                    return hint;
            }
            for (const auto &tr : p.tracks)
                if ((tr.kind == TrackKind::Audio) == audio && !tr.locked && !tr.captions && p.is_free(tr.id, start, dur) &&
                    (audio || tr.kind == TrackKind::Video || m.type == MediaType::Image))
                    return tr.id;
            const TrackKind kind = audio ? TrackKind::Audio : TrackKind::Video;
            const int max = audio ? Project::kMaxAudioTracks : Project::kMaxVideoTracks;
            if (p.count_tracks(kind) >= max)
                return 0;
            const int n = p.count_tracks(kind) + 1;
            const int id = p.add_track(kind, std::string(audio ? "Audio " : "Video ") + std::to_string(n));
            if (!audio) {
                // New picture tracks go above the other video tracks, under titles.
                Track tr = *p.track(id);
                p.tracks.pop_back();
                std::size_t pos = 0;
                for (std::size_t i = 0; i < p.tracks.size(); ++i)
                    if (p.tracks[i].kind == TrackKind::Video)
                        pos = i + 1;
                p.tracks.insert(p.tracks.begin() + std::ptrdiff_t(pos), tr);
            }
            return id;
        };
        Clip c;
        c.kind = m.type == MediaType::Image ? ClipKind::Image : ClipKind::Media;
        c.path = m.path;
        c.name = m.name;
        c.in = 0;
        c.out = len;
        c.start = t;
        c.source_length = m.type == MediaType::Image ? 0 : m.duration;
        if (m.type == MediaType::Image) {
            // Big pictures fill the frame; small ones (logos) sit on top.
            c.fit = m.width >= p.width / 2 || m.height >= p.height / 2;
            if (!c.fit) {
                c.xf.x = (p.width - m.width) / 2.0;
                c.xf.y = (p.height - m.height) / 2.0;
            }
        }
        int vid = 0, aid = 0;
        if (m.has_video || m.type == MediaType::Image) {
            const int tr = pick(false, t, len, track_hint);
            if (!tr)
                return false;
            vid = p.add_clip(tr, c);
            if (!vid)
                return false;
        }
        if (m.has_audio && m.type != MediaType::Image) {
            const Track *hint = p.track(track_hint);
            const int tr = pick(true, t, len, hint && hint->kind == TrackKind::Audio && !vid ? track_hint : 0);
            if (tr)
                aid = p.add_clip(tr, c);
        }
        if (vid && aid)
            p.link(vid, aid);
        result = vid ? vid : aid;
        return result != 0;
    });
    if (result)
        select(result);
    return result;
}

// ---------------------------------------------------------------- autosave

std::string Editor::autosave_file() const { return cache_dir("autosave") + "/" + session_id_ + ".lve"; }

bool Editor::autosave() {
    if (!dirty() || project.revision() == autosaved_revision_ || autosave_busy_)
        return false;
    Project copy;
    {
        std::lock_guard<std::mutex> lock(mutex);
        copy = project;
    }
    const std::string file = autosave_file();
    const std::string path = path_;
    wait_autosave();
    autosave_busy_ = true;
    autosave_thread_ = std::thread([this, copy, file, path] {
        std::string err;
        const bool ok = save_project(copy, file, &err);
        if (ok) {
            std::ofstream info(file + ".info");
            info << "pid " << getpid() << "\n" << "project " << path << "\n";
        }
        {
            std::lock_guard<std::mutex> lock(autosave_mutex_);
            autosave_ok_ = ok;
            autosave_error_ = err;
            autosave_wrote_ = copy.revision();
        }
        autosaved_.emit();
    });
    return true;
}

void Editor::wait_autosave() {
    if (autosave_thread_.joinable())
        autosave_thread_.join();
    autosave_busy_ = false;
}

void Editor::on_autosaved() {
    wait_autosave();
    bool ok;
    std::string err;
    std::uint64_t rev;
    {
        std::lock_guard<std::mutex> lock(autosave_mutex_);
        ok = autosave_ok_;
        err = autosave_error_;
        rev = autosave_wrote_;
    }
    if (!ok) {
        std::fprintf(stderr, "lunduke-video-editor: autosave: %s\n", err.c_str());
        return;
    }
    autosaved_revision_ = rev;
    autosave_time_ = now_label();
    signal_file.emit();
}

void Editor::remove_autosave() {
    wait_autosave();
    const std::string file = autosave_file();
    g_unlink(file.c_str());
    g_unlink((file + ".info").c_str());
    autosave_time_.clear();
}

void Editor::remember_disk_stamp(const std::string &path) {
    stamp_valid_ = false;
    stamp_sum_.clear();
    if (path.empty())
        return;
    gchar *data = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(path.c_str(), &data, &len, nullptr))
        return;
    gchar *sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, reinterpret_cast<const guchar *>(data), len);
    stamp_sum_ = sum ? sum : "";
    g_free(sum);
    g_free(data);
    stamp_valid_ = !stamp_sum_.empty();
}

bool Editor::disk_changed_since_stamp(const std::string &path) const {
    if (!stamp_valid_ || path.empty())
        return false;
    // A missing file has nothing left to overwrite.
    if (!g_file_test(path.c_str(), G_FILE_TEST_EXISTS))
        return false;
    gchar *data = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(path.c_str(), &data, &len, nullptr))
        return true;
    gchar *sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, reinterpret_cast<const guchar *>(data), len);
    const bool changed = !sum || stamp_sum_ != sum;
    g_free(sum);
    g_free(data);
    return changed;
}

void Editor::release_project_lock() {
    if (lock_path_.empty())
        return;
    std::ifstream in(lock_path_);
    int pid = 0;
    if (in)
        in >> pid;
    if (pid == int(getpid()))
        g_unlink(lock_path_.c_str());
    lock_path_.clear();
}

void Editor::take_project_lock(const std::string &path) {
    other_instance_ = false;
    if (path.empty())
        return;
    gchar *canon = g_canonicalize_filename(path.c_str(), nullptr);
    gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, canon, -1);
    const std::string next = cache_dir("locks") + "/" + (sum ? sum : "project") + ".lock";
    g_free(sum);
    g_free(canon);
    if (next != lock_path_)
        release_project_lock();
    lock_path_ = next;
    int pid = 0;
    {
        std::ifstream in(lock_path_);
        if (in)
            in >> pid;
    }
    if (pid > 0 && pid != int(getpid()) && kill(pid, 0) == 0) {
        other_instance_ = true;
        return;
    }
    std::ofstream out(lock_path_);
    if (out)
        out << getpid() << "\n";
}

std::vector<Editor::Recovery> Editor::find_recoveries() {
    std::vector<Recovery> out;
    const std::string dir = cache_dir("autosave");
    GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
    if (!d)
        return out;
    while (const char *name = g_dir_read_name(d)) {
        const std::string n = name;
        if (n.size() < 5 || n.compare(n.size() - 5, 5, ".info") != 0)
            continue;
        const std::string info = dir + "/" + n;
        std::ifstream in(info);
        std::string key, line, project;
        long pid = 0;
        while (std::getline(in, line)) {
            if (line.rfind("pid ", 0) == 0)
                pid = std::atol(line.c_str() + 4);
            else if (line.rfind("project ", 0) == 0)
                project = line.substr(8);
        }
        // Still open in another window: not ours to recover.
        if (pid > 0 && pid != getpid() && kill(pid_t(pid), 0) == 0)
            continue;
        Recovery r;
        r.autosave = info.substr(0, info.size() - 5);
        r.original = project;
        if (!g_file_test(r.autosave.c_str(), G_FILE_TEST_EXISTS))
            continue;
        GStatBuf st;
        if (g_stat(r.autosave.c_str(), &st) == 0) {
            char buf[64];
            std::strftime(buf, sizeof buf, "%b %-d, %-I:%M %p", std::localtime(&st.st_mtime));
            r.when = buf;
        }
        out.push_back(r);
    }
    g_dir_close(d);
    return out;
}

void Editor::discard_recovery(const Recovery &r) {
    g_unlink(r.autosave.c_str());
    g_unlink((r.autosave + ".info").c_str());
}

// ---------------------------------------------------------------- recent

std::vector<std::string> Editor::recent() const {
    std::vector<std::string> out;
    std::ifstream in(config_dir() + "/recent");
    std::string line;
    while (std::getline(in, line))
        if (!line.empty() && g_file_test(line.c_str(), G_FILE_TEST_EXISTS))
            out.push_back(line);
    return out;
}

void Editor::add_recent(const std::string &path) {
    std::vector<std::string> list = recent();
    list.erase(std::remove(list.begin(), list.end(), path), list.end());
    list.insert(list.begin(), path);
    if (list.size() > 10)
        list.resize(10);
    std::string text;
    for (const auto &p : list)
        text += p + "\n";
    g_file_set_contents((config_dir() + "/recent").c_str(), text.c_str(), gssize(text.size()), nullptr);
}
