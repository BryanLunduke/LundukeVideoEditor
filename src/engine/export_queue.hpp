// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Export queue: several jobs with their own preset, path and In/Out range,
// run one after another. User presets and the last export settings live in
// the app config so they survive a restart.

#include "exporter.hpp"


#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lve {

enum class JobStatus { Queued, Running, Done, Failed, Cancelled };

struct ExportJob {
    int id = 0;
    std::string name;
    Project project;
    ExportSettings settings;
    JobStatus status = JobStatus::Queued;
    double progress = 0;
    std::string error;
    ExportResult result;
};

struct UserExportPreset {
    std::string id;
    std::string name;
    ExportSettings settings;
};

// ~/.config/lunduke-video-editor (or $XDG_CONFIG_HOME). Tests override
// XDG_CONFIG_HOME.
std::string export_config_dir();
std::vector<UserExportPreset> load_user_presets();
bool save_user_preset(const UserExportPreset &preset, std::string *error = nullptr);
bool delete_user_preset(const std::string &id, std::string *error = nullptr);
bool save_last_export(const ExportSettings &settings, const std::string &preset_id = "");
bool load_last_export(ExportSettings &settings, std::string *preset_id = nullptr);

class ExportQueue {
public:
    ExportQueue() = default;
    ~ExportQueue();
    ExportQueue(const ExportQueue &) = delete;
    ExportQueue &operator=(const ExportQueue &) = delete;

    int add(const Project &project, const ExportSettings &settings, const std::string &name = "");
    bool remove(int id);
    bool move(int id, int delta);  // -1 up, +1 down
    bool cancel(int id);           // queued: drop; running: stop this job
    void cancel_all();
    void clear_finished();

    // Start the worker if it is idle. Jobs run one after another.
    void start();
    bool running() const { return running_; }
    void wait();  // join the worker (tests)

    std::vector<ExportJob> snapshot() const;
    int current_id() const { return current_id_; }

    std::function<void()> on_changed;  // called from the worker; UI marshals

private:
    void worker();
    int next_id_ = 1;
    mutable std::mutex mutex_;
    std::vector<ExportJob> jobs_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::atomic<int> current_id_{0};
    std::atomic<int> cancel_id_{0};
};

ExportQueue &app_export_queue();

// Soft-subtitle codec for a container path: mov_text, srt or webvtt.
std::string subtitle_codec_for_path(const std::string &path);
// Hide captions tracks (soft-only or none) on a copy of the project.
Project project_for_caption_export(const Project &project, CaptionExport mode);

}  // namespace lve
