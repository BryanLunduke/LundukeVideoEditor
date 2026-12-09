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

constexpr int kProjectFormat = 1;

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
