// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Which frame the preview shows at a clock time. Frame k starts at
// project.frame_time(k) (the export's frame grid). The preview used to divide
// by a truncated frame duration (33366 us at 29.97), which put the picture one
// frame behind the sound from the start and let it drift further behind
// over long sessions (review-1 B3).

#include "../engine/timeline.hpp"

#include <cstdint>

namespace lve {

// The frame showing at clock time NOW (-1 before the start).
inline std::int64_t preview_frame_at(const Project &p, Micros now) { return now >= 0 ? p.frame_at(now) : -1; }

// When frame K starts, on the same grid as export.
inline Micros preview_frame_time(const Project &p, std::int64_t k) { return p.frame_time(k); }

}  // namespace lve
