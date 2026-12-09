// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Undo and redo by whole-project snapshots. A project is small (a few
// hundred clips at most), so a copy per edit is cheap and can never get out
// of step with the edit code.

#include "timeline.hpp"

#include <deque>
#include <string>

namespace lve {

class History {
public:
    explicit History(std::size_t limit = 300) : limit_(limit) {}

    // Call before an edit with the project as it is now.
    void checkpoint(const Project &before, const std::string &label);
    // Drop the last checkpoint (the edit it was for did nothing).
    void discard_last();
    bool can_undo() const { return !undo_.empty(); }
    bool can_redo() const { return !redo_.empty(); }
    std::string undo_label() const { return undo_.empty() ? std::string() : undo_.back().label; }
    std::string redo_label() const { return redo_.empty() ? std::string() : redo_.back().label; }
    // Swap `current` for the state before the last edit. Returns false if none.
    bool undo(Project &current);
    bool redo(Project &current);
    void clear();
    std::size_t undo_size() const { return undo_.size(); }
    std::size_t redo_size() const { return redo_.size(); }
    // The revision the last undo/redo snapshot had before it was restored
    // (and given a fresh one), so the editor can tell when undo walks back to
    // the saved state (review-1 U5).
    std::uint64_t restored_revision() const { return restored_; }

private:
    struct Entry {
        Project project;
        std::string label;
    };
    std::deque<Entry> undo_, redo_;
    std::size_t limit_;
    std::uint64_t restored_ = 0;
};

}  // namespace lve
