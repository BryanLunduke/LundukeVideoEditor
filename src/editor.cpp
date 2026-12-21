// SPDX-License-Identifier: GPL-3.0-or-later

#include "editor.hpp"

#include "engine/media.hpp"
#include "engine/project_io.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <signal.h>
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
    analyzer.set_notify([this](const std::string &) { analyzed_.emit(); });
    analyzed_.connect(sigc::mem_fun(*this, &Editor::on_analyzed));
    imported_.connect(sigc::mem_fun(*this, &Editor::on_imported));
    autosaved_.connect(sigc::mem_fun(*this, &Editor::on_autosaved));
    reset();
}

Editor::~Editor() {
    analyzer.set_notify(nullptr);
    cancel_imports();
    for (auto &th : import_threads_)
        if (th.joinable())
            th.join();
    wait_autosave();
}

void Editor::on_analyzed() { signal_media.emit(); }

void Editor::notify_changed() {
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
        Glib::signal_idle().connect_once([this] { drag_cancelled_ = false; });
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
    path_.clear();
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
    remove_autosave();
    {
        std::lock_guard<std::mutex> lock(mutex);
        project = std::move(p);
    }
    history.clear();
    path_ = path;
    selected_ = 0;
    selection_.clear();
    playhead_ = 0;
    saved_revision_ = project.revision();
    autosaved_revision_ = saved_revision_;
    autosave_time_.clear();
    for (const auto &m : project.media) {
        if (m.pending)
            import_async(m.path);
        else if (g_file_test(m.path.c_str(), G_FILE_TEST_EXISTS))
            analyzer.add(m);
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
    if (!save_project(copy, path, error))
        return false;
    // The old autosave belonged to the old name.
    remove_autosave();
    path_ = path;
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

void Editor::import_async(const std::string &path, const std::function<void(bool, std::string)> &done) {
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
    if (have && !have->pending) {
        if (done)
            done(true, {});
        return;
    }
    const std::string probe_path = have ? have->path : path;
    const std::string probe_key = canonical_media_path(probe_path);
    {
        std::lock_guard<std::mutex> lock(import_mutex_);
        if (active_import_probes_.count(probe_key)) {
            // Probe already running for this path: wait for that job.
            if (done)
                import_waiters_[probe_path].push_back(done);
            return;
        }
        active_import_probes_.insert(probe_key);
        if (done)
            import_waiters_[probe_path].push_back(done);
    }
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
        notify_changed();
    }
    const std::uint64_t gen = import_gen_.load();
    ++import_jobs_;
    import_threads_.emplace_back([this, probe_path, probe_key, gen] {
        ImportDone r;
        r.path = probe_path;
        r.gen = gen;
        r.ok = probe_media(probe_path, r.item, &r.error);
        {
            std::lock_guard<std::mutex> lock(import_mutex_);
            import_done_.push_back(std::move(r));
            active_import_probes_.erase(probe_key);
        }
        imported_.emit();
        --import_jobs_;
    });
}

void Editor::cancel_imports() {
    ++import_gen_;
    // Leave worker probes to finish; their results are ignored.
}

bool Editor::import_pending() const { return import_jobs_.load() > 0; }

void Editor::on_imported() {
    std::vector<ImportDone> done;
    {
        std::lock_guard<std::mutex> lock(import_mutex_);
        done.swap(import_done_);
    }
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
    for (auto &r : done) {
        auto cbs = take_waiters(r.path);
        if (r.done)
            cbs.push_back(r.done);
        auto report = [&](bool ok, const std::string &err) {
            for (auto &cb : cbs)
                if (cb)
                    cb(ok, err);
        };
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
            // The placeholder was removed before probing finished.
            report(false, {});
            continue;
        }
        if (!r.ok) {
            edit("Import failed", [&](Project &p) {
                p.media.erase(std::remove_if(p.media.begin(), p.media.end(),
                                             [&](const MediaItem &m) { return m.path == r.path && m.pending; }),
                              p.media.end());
                return true;
            });
            report(false, r.error);
            continue;
        }
        r.item.pending = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            project.media.erase(std::remove_if(project.media.begin(), project.media.end(),
                                               [&](const MediaItem &m) { return m.path == r.path && m.pending; }),
                                project.media.end());
        }
        const MediaItem item = r.item;
        edit("Import " + item.name, [&](Project &p) {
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
            return true;
        });
        analyzer.add(item);
        report(true, {});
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
    const std::string file = autosave_file();
    g_unlink(file.c_str());
    g_unlink((file + ".info").c_str());
    autosave_time_.clear();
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
