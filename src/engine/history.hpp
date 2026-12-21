// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Undo and redo. Round 2 keeps track-level snapshots with structural
// sharing: unchanged tracks are shared between steps, so a one-clip edit
// does not copy the whole project. A project is still restored as a whole
// so the edit code cannot get out of step.

#include "timeline.hpp"

#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace lve {

// Rough heap size of a project snapshot (review-1 M2).
std::size_t approx_bytes(const Project &p);

class History {
public:
    // At most `limit` undo steps, and the undo and redo snapshots together
    // stay under `budget` bytes (the newest step is always kept). 128 MB is
    // about 450 steps of a 200-clip project, or 90 of a 2,000-clip film.
    static constexpr std::size_t kDefaultBudget = std::size_t(128) << 20;
    explicit History(std::size_t limit = 300, std::size_t budget = kDefaultBudget) : limit_(limit), budget_(budget) {}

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
    std::size_t bytes() const { return bytes_; }
    // The revision the last undo/redo snapshot had before it was restored
    // (and given a fresh one), so the editor can tell when undo walks back to
    // the saved state (review-1 U5).
    std::uint64_t restored_revision() const { return restored_; }

    // Track-level snapshot used by timeline drags (round 2).
    struct TrackSnap {
        Project shell;
        std::vector<std::shared_ptr<Track>> tracks;
        std::vector<std::vector<std::shared_ptr<Track>>> sequence_tracks;
    };
    static TrackSnap snapshot_tracks(const Project &p);
    // Share unchanged tracks with `share_with` (round 5A).
    static TrackSnap snapshot_tracks(const Project &p, const TrackSnap *share_with);
    static void restore_tracks(Project &p, const TrackSnap &s);
    // Copy `src` into `dst`, keeping dst tracks that still match `src`.
    static void assign_sharing(Project &dst, const Project &src);
    void checkpoint(const TrackSnap &before, const std::string &label);

private:
    struct Entry {
        Project shell;  // everything but tracks (tracks live in `tracks`)
        std::vector<std::shared_ptr<Track>> tracks;
        std::vector<std::vector<std::shared_ptr<Track>>> sequence_tracks;
        std::string label;
        std::size_t bytes = 0;
        std::uint64_t revision = 0;
    };
    Entry capture(const Project &p, const std::string &label, const Entry *share_with) const;
    static Project materialise(const Entry &e);
    void push(std::deque<Entry> &to, Entry e);
    void trim();
    std::deque<Entry> undo_, redo_;
    std::size_t limit_;
    std::size_t budget_;
    std::size_t bytes_ = 0;
    std::uint64_t restored_ = 0;
};

}  // namespace lve
