// SPDX-License-Identifier: GPL-3.0-or-later

#include "history.hpp"

namespace lve {

void History::checkpoint(const Project &before, const std::string &label) {
    undo_.push_back({before, label});
    while (undo_.size() > limit_)
        undo_.pop_front();
    redo_.clear();
}

void History::discard_last() {
    if (!undo_.empty())
        undo_.pop_back();
}

bool History::undo(Project &current) {
    if (undo_.empty())
        return false;
    Entry e = std::move(undo_.back());
    undo_.pop_back();
    redo_.push_back({current, e.label});
    restored_ = e.project.revision();
    current = std::move(e.project);
    current.touch();
    return true;
}

bool History::redo(Project &current) {
    if (redo_.empty())
        return false;
    Entry e = std::move(redo_.back());
    redo_.pop_back();
    undo_.push_back({current, e.label});
    restored_ = e.project.revision();
    current = std::move(e.project);
    current.touch();
    return true;
}

void History::clear() {
    undo_.clear();
    redo_.clear();
}

}  // namespace lve
