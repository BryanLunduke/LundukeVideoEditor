// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "timeline.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace lve {

// What a nested sequence shows and plays, as text: its tracks and clips,
// the sequences inside it, and the project's picture and sound format.
// Equal signatures give the same picture and sound, so a nested source is
// kept until the signature changes (an edit inside it, or in a sequence it
// contains), not reopened after every edit elsewhere.
std::string nested_signature(const Project &p, int sequence);

// Remembers nested_signature per sequence for one project revision, so a
// frame doesn't serialise the sequence again.
class NestedSignatures {
public:
    const std::string &get(const Project &p, int sequence);

private:
    std::uint64_t revision_ = ~std::uint64_t(0);
    std::map<int, std::string> sig_;
};

}  // namespace lve
