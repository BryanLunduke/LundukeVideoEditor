// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// vidstabdetect analysis for Stabilize. Preview never waits for a .trf:
// missing analysis is queued on a background lane and the preview uses
// deshake until the file is ready. Export waits (with progress and cancel)
// so the written picture is fully stabilized. Analysis covers the clip's
// used source range plus padding, keyed by media, range and parameters.

#include "timeline.hpp"

#include <atomic>
#include <functional>
#include <string>

namespace lve {

constexpr Micros kStabilizePad = 2 * kSecond;

std::string stabilize_key(const Clip &c);
std::string stabilize_trf_path(const Clip &c);
// True when the .trf for this clip is already known ready (no disk IO after
// the first lookup of that key).
bool stabilize_ready(const Clip &c);
// Queue background analysis. Returns immediately.
void stabilize_request(const Clip &c);
// Make the .trf now (export / tests). progress returns false to cancel.
bool stabilize_ensure(const Clip &c, const std::function<bool(double)> &progress = {},
                      const std::atomic<bool> *stop = nullptr);
void stabilize_cancel_path(const std::string &path);
void stabilize_cancel_all();
// Drop jobs whose clips are gone or no longer stabilized.
void stabilize_sync_project(const Project &p);

struct StabilizeStatus {
    int queued = 0;
    std::string current;
    double progress = 0;
    bool running = false;
};
StabilizeStatus stabilize_status();
void stabilize_set_notify(std::function<void(const std::string &path)> fn);

// Optical-flow conform cache on the background lane (same Missing/Running/Ready
// bar as stabilize). Preview blends until the ProRes file exists.
void flow_request(const Clip &c, double project_fps);
bool flow_ready(const Clip &c, double project_fps);
bool flow_ensure(const Clip &c, double project_fps, const std::function<bool(double)> &progress = {},
                 const std::atomic<bool> *stop = nullptr);
void flow_cancel_path(const std::string &path);
void flow_cancel_all();
void flow_sync_project(const Project &p);
void flow_set_notify(std::function<void(const std::string &path)> fn);
StabilizeStatus flow_status();
bool flow_running(const Clip &c);
bool flow_wait_idle(int timeout_ms);

enum class HeavyCache { None, Missing, Running, Ready };
// Timeline render bar: stabilize .trf and optical-flow conform cache.
// After the first lookup of a key, later paints do not touch the disk.
HeavyCache clip_heavy_cache(const Clip &c, double project_fps = 0);
double clip_heavy_progress(const Clip &c, double project_fps = 0);
void note_conform_ready(const std::string &file, bool ready);

// Tests.
int stabilize_jobs_started();
Micros stabilize_last_from();
Micros stabilize_last_to();
void stabilize_reset_counters();
bool stabilize_wait_idle(int timeout_ms);

}  // namespace lve
