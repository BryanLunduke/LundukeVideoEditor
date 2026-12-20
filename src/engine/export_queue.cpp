// SPDX-License-Identifier: GPL-3.0-or-later

#include "export_queue.hpp"

#include "captions.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace lve {

std::string export_config_dir() {
    const char *xdg = g_getenv("XDG_CONFIG_HOME");
    const std::string base = xdg && *xdg ? xdg : std::string(g_get_home_dir()) + "/.config";
    return base + "/lunduke-video-editor";
}

namespace {

std::string presets_path() { return export_config_dir() + "/export-presets.ini"; }
std::string last_path() { return export_config_dir() + "/last-export.ini"; }

void ensure_dir() { g_mkdir_with_parents(export_config_dir().c_str(), 0755); }

std::string kv_escape(const std::string &s) {
    std::string o;
    for (char c : s) {
        if (c == '\\' || c == '\n' || c == '=')
            o += '\\';
        if (c == '\n')
            o += 'n';
        else
            o += c;
    }
    return o;
}

std::string kv_unescape(const std::string &s) {
    std::string o;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            o += s[i + 1] == 'n' ? '\n' : s[i + 1];
            ++i;
        } else {
            o += s[i];
        }
    }
    return o;
}

void write_settings(std::ostream &out, const ExportSettings &s) {
    out << "path=" << kv_escape(s.path) << "\n";
    out << "video=" << int(s.video) << "\n";
    out << "audio=" << int(s.audio) << "\n";
    out << "width=" << s.width << "\n";
    out << "height=" << s.height << "\n";
    out << "fps_num=" << s.fps_num << "\n";
    out << "fps_den=" << s.fps_den << "\n";
    out << "video_codec=" << kv_escape(s.video_codec) << "\n";
    out << "audio_codec=" << kv_escape(s.audio_codec) << "\n";
    out << "speed=" << kv_escape(s.speed) << "\n";
    out << "profile=" << kv_escape(s.profile) << "\n";
    out << "pix_fmt=" << kv_escape(s.pix_fmt) << "\n";
    out << "lut=" << kv_escape(s.lut) << "\n";
    out << "lut_from_project=" << int(s.lut_from_project) << "\n";
    out << "crf=" << s.crf << "\n";
    out << "audio_bitrate=" << s.audio_bitrate << "\n";
    out << "loudnorm=" << int(s.loudnorm) << "\n";
    out << "loudness_target=" << s.loudness_target << "\n";
    out << "true_peak=" << s.true_peak << "\n";
    out << "start=" << s.start << "\n";
    out << "end=" << s.end << "\n";
    out << "render_threads=" << s.render_threads << "\n";
    out << "captions=" << int(s.captions) << "\n";
    out << "chapters=" << int(s.chapters) << "\n";
}

bool read_settings_file(const std::string &path, ExportSettings &s, std::string *preset_id) {
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line[0] == '[')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string k = line.substr(0, eq);
        const std::string v = kv_unescape(line.substr(eq + 1));
        if (k == "preset" && preset_id)
            *preset_id = v;
        else if (k == "path")
            s.path = v;
        else if (k == "video")
            s.video = v != "0";
        else if (k == "audio")
            s.audio = v != "0";
        else if (k == "width")
            s.width = std::atoi(v.c_str());
        else if (k == "height")
            s.height = std::atoi(v.c_str());
        else if (k == "fps_num")
            s.fps_num = std::atoi(v.c_str());
        else if (k == "fps_den")
            s.fps_den = std::max(1, std::atoi(v.c_str()));
        else if (k == "video_codec")
            s.video_codec = v;
        else if (k == "audio_codec")
            s.audio_codec = v;
        else if (k == "speed")
            s.speed = v;
        else if (k == "profile")
            s.profile = v;
        else if (k == "pix_fmt")
            s.pix_fmt = v;
        else if (k == "lut")
            s.lut = v;
        else if (k == "lut_from_project")
            s.lut_from_project = v != "0";
        else if (k == "crf")
            s.crf = std::atoi(v.c_str());
        else if (k == "audio_bitrate")
            s.audio_bitrate = std::atoi(v.c_str());
        else if (k == "loudnorm")
            s.loudnorm = v != "0";
        else if (k == "loudness_target")
            s.loudness_target = std::atof(v.c_str());
        else if (k == "true_peak")
            s.true_peak = std::atof(v.c_str());
        else if (k == "start")
            s.start = std::atoll(v.c_str());
        else if (k == "end")
            s.end = std::atoll(v.c_str());
        else if (k == "render_threads")
            s.render_threads = std::atoi(v.c_str());
        else if (k == "captions")
            s.captions = CaptionExport(std::clamp(std::atoi(v.c_str()), 0, 3));
        else if (k == "chapters")
            s.chapters = v != "0";
    }
    return true;
}

}  // namespace

std::vector<UserExportPreset> load_user_presets() {
    std::vector<UserExportPreset> out;
    std::ifstream in(presets_path());
    if (!in)
        return out;
    UserExportPreset cur;
    bool in_preset = false;
    std::string line;
    auto flush = [&] {
        if (in_preset && !cur.id.empty())
            out.push_back(cur);
        cur = UserExportPreset{};
        in_preset = false;
    };
    while (std::getline(in, line)) {
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            flush();
            cur.id = line.substr(1, line.size() - 2);
            in_preset = true;
            continue;
        }
        if (!in_preset)
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string k = line.substr(0, eq);
        const std::string v = kv_unescape(line.substr(eq + 1));
        if (k == "name")
            cur.name = v;
        else if (k == "path")
            cur.settings.path = v;
        else if (k == "video")
            cur.settings.video = v != "0";
        else if (k == "audio")
            cur.settings.audio = v != "0";
        else if (k == "width")
            cur.settings.width = std::atoi(v.c_str());
        else if (k == "height")
            cur.settings.height = std::atoi(v.c_str());
        else if (k == "fps_num")
            cur.settings.fps_num = std::atoi(v.c_str());
        else if (k == "fps_den")
            cur.settings.fps_den = std::max(1, std::atoi(v.c_str()));
        else if (k == "video_codec")
            cur.settings.video_codec = v;
        else if (k == "audio_codec")
            cur.settings.audio_codec = v;
        else if (k == "speed")
            cur.settings.speed = v;
        else if (k == "crf")
            cur.settings.crf = std::atoi(v.c_str());
        else if (k == "audio_bitrate")
            cur.settings.audio_bitrate = std::atoi(v.c_str());
        else if (k == "loudness_target")
            cur.settings.loudness_target = std::atof(v.c_str());
        else if (k == "start")
            cur.settings.start = std::atoll(v.c_str());
        else if (k == "end")
            cur.settings.end = std::atoll(v.c_str());
        else if (k == "captions")
            cur.settings.captions = CaptionExport(std::clamp(std::atoi(v.c_str()), 0, 3));
        else if (k == "chapters")
            cur.settings.chapters = v != "0";
        else if (k == "profile")
            cur.settings.profile = v;
        else if (k == "pix_fmt")
            cur.settings.pix_fmt = v;
    }
    flush();
    return out;
}

bool save_user_preset(const UserExportPreset &preset, std::string *error) {
    if (preset.id.empty() || preset.name.empty()) {
        if (error)
            *error = "a preset needs a name";
        return false;
    }
    auto all = load_user_presets();
    bool replaced = false;
    for (auto &p : all) {
        if (p.id == preset.id) {
            p = preset;
            replaced = true;
        }
    }
    if (!replaced)
        all.push_back(preset);
    ensure_dir();
    std::ofstream out(presets_path());
    if (!out) {
        if (error)
            *error = "cannot write export presets";
        return false;
    }
    for (const auto &p : all) {
        out << "[" << p.id << "]\n";
        out << "name=" << kv_escape(p.name) << "\n";
        write_settings(out, p.settings);
        out << "\n";
    }
    return true;
}

bool delete_user_preset(const std::string &id, std::string *error) {
    auto all = load_user_presets();
    const auto n = all.size();
    all.erase(std::remove_if(all.begin(), all.end(), [&](const UserExportPreset &p) { return p.id == id; }), all.end());
    if (all.size() == n) {
        if (error)
            *error = "no such preset";
        return false;
    }
    ensure_dir();
    std::ofstream out(presets_path());
    if (!out) {
        if (error)
            *error = "cannot write export presets";
        return false;
    }
    for (const auto &p : all) {
        out << "[" << p.id << "]\n";
        out << "name=" << kv_escape(p.name) << "\n";
        write_settings(out, p.settings);
        out << "\n";
    }
    return true;
}

bool save_last_export(const ExportSettings &settings, const std::string &preset_id) {
    ensure_dir();
    std::ofstream out(last_path());
    if (!out)
        return false;
    if (!preset_id.empty())
        out << "preset=" << kv_escape(preset_id) << "\n";
    write_settings(out, settings);
    return true;
}

bool load_last_export(ExportSettings &settings, std::string *preset_id) {
    return read_settings_file(last_path(), settings, preset_id);
}

ExportQueue::~ExportQueue() {
    cancel_all();
    wait();
}

int ExportQueue::add(const Project &project, const ExportSettings &settings, const std::string &name) {
    std::lock_guard<std::mutex> lock(mutex_);
    ExportJob j;
    j.id = next_id_++;
    j.name = name.empty() ? settings.path : name;
    j.project = project;
    j.settings = settings;
    jobs_.push_back(std::move(j));
    return jobs_.back().id;
}

bool ExportQueue::remove(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
        if (it->id != id)
            continue;
        if (it->status == JobStatus::Running)
            return false;
        jobs_.erase(it);
        return true;
    }
    return false;
}

bool ExportQueue::move(int id, int delta) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < jobs_.size(); ++i) {
        if (jobs_[i].id != id)
            continue;
        if (jobs_[i].status != JobStatus::Queued)
            return false;
        const int j = int(i) + delta;
        if (j < 0 || j >= int(jobs_.size()) || jobs_[std::size_t(j)].status != JobStatus::Queued)
            return false;
        std::swap(jobs_[i], jobs_[std::size_t(j)]);
        return true;
    }
    return false;
}

bool ExportQueue::cancel(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &j : jobs_) {
        if (j.id != id)
            continue;
        if (j.status == JobStatus::Queued) {
            j.status = JobStatus::Cancelled;
            return true;
        }
        if (j.status == JobStatus::Running) {
            cancel_id_ = id;
            return true;
        }
    }
    return false;
}

void ExportQueue::cancel_all() {
    stop_ = true;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &j : jobs_) {
        if (j.status == JobStatus::Queued)
            j.status = JobStatus::Cancelled;
        if (j.status == JobStatus::Running)
            cancel_id_ = j.id;
    }
}

void ExportQueue::clear_finished() {
    std::lock_guard<std::mutex> lock(mutex_);
    jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(),
                               [](const ExportJob &j) {
                                   return j.status == JobStatus::Done || j.status == JobStatus::Failed ||
                                          j.status == JobStatus::Cancelled;
                               }),
                jobs_.end());
}

void ExportQueue::start() {
    if (running_)
        return;
    wait();
    stop_ = false;
    running_ = true;
    thread_ = std::thread([this] { worker(); });
}

void ExportQueue::wait() {
    if (thread_.joinable())
        thread_.join();
    running_ = false;
}

std::vector<ExportJob> ExportQueue::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_;
}

void ExportQueue::worker() {
    for (;;) {
        ExportJob *job = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto &j : jobs_) {
                if (j.status == JobStatus::Queued) {
                    j.status = JobStatus::Running;
                    j.progress = 0;
                    job = &j;
                    current_id_ = j.id;
                    break;
                }
            }
        }
        if (!job)
            break;
        if (on_changed)
            on_changed();
        ExportSettings s = job->settings;
        const int id = job->id;
        s.progress = [this, id](double f) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto &j : jobs_)
                    if (j.id == id)
                        j.progress = f;
            }
            if (on_changed)
                on_changed();
            return !stop_.load() && cancel_id_.load() != id;
        };
        ExportResult r = export_project(job->project, s);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto &j : jobs_) {
                if (j.id != id)
                    continue;
                j.result = r;
                j.progress = r.ok ? 1 : j.progress;
                if (r.ok)
                    j.status = JobStatus::Done;
                else if (r.cancelled)
                    j.status = JobStatus::Cancelled;
                else {
                    j.status = JobStatus::Failed;
                    j.error = r.error;
                }
            }
            if (cancel_id_.load() == id)
                cancel_id_ = 0;
            current_id_ = 0;
        }
        if (on_changed)
            on_changed();
        if (stop_)
            break;
    }
    running_ = false;
}

ExportQueue &app_export_queue() {
    static ExportQueue q;
    return q;
}

std::string subtitle_codec_for_path(const std::string &path) {
    const auto dot = path.rfind('.');
    std::string ext = dot == std::string::npos ? "" : path.substr(dot + 1);
    for (char &c : ext)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ext == "mkv")
        return "srt";
    if (ext == "webm")
        return "webvtt";
    return "mov_text";  // mp4, mov, m4v
}

Project project_for_caption_export(const Project &project, CaptionExport mode) {
    Project p = project;
    if (mode == CaptionExport::Burn || mode == CaptionExport::Both)
        return p;
    for (auto &t : p.tracks)
        if (t.captions)
            t.hidden = true;
    p.touch();
    return p;
}

}  // namespace lve
