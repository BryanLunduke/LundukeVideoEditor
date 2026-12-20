// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The .lve project file: small, readable XML. Media paths are stored both
// absolute and relative to the project file, so a project folder can be
// moved or copied to another computer. Saves are atomic (write a temporary
// file, then rename), so a crash mid-save never leaves a broken project.

#include "timeline.hpp"

#include <string>
#include <vector>

namespace lve {

// Format 2 adds clip speed, freeze frames, keyframes and captions. Format 3
// adds sequences, grades and interpret. Format 4 adds media-bin folders,
// labels, favourites, clip pan and track ducking. Format 5 adds rolling and
// crawling title animations. A file that uses none of the later features is
// still written as the oldest format that fits, so older versions open it;
// they refuse a newer format with a clear message.
constexpr int kProjectFormat = 5;
int project_format_needed(const Project &project);
// Fold old Volume (dB) effects into clip volume; returns how many.
int fold_volume_effects(Project &project);

std::string project_to_xml(const Project &project, const std::string &base_dir);
// `missing` gets media paths that do not exist on this computer.
bool project_from_xml(const std::string &xml, const std::string &base_dir, Project &out, std::string *error,
                      std::vector<std::string> *missing = nullptr);

bool save_project(const Project &project, const std::string &path, std::string *error);
bool load_project(const std::string &path, Project &out, std::string *error,
                  std::vector<std::string> *missing = nullptr);

// Path helpers (exposed for tests).
std::string relative_path(const std::string &path, const std::string &base_dir);
std::string dir_of(const std::string &path);

}  // namespace lve
