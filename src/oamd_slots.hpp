// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "oamd_isf_format.hpp"
#include <ooa/oamd.hpp>

namespace ooa::detail {

// OAMD standard beds and TrueHD Table 18 use the same low-bit-first group order.
inline void append_standard_bed(std::vector<OamdSlot>& slots, unsigned instance, unsigned mask) {
    using S = OamdSpeaker;
    struct Group {
        S first;
        std::optional<S> second;
    };
    constexpr Group groups[]{
        {S::left, S::right}, {S::centre, {}}, {S::lfe, {}},
        {S::left_surround, S::right_surround}, {S::left_back, S::right_back},
        {S::top_front_left, S::top_front_right}, {S::top_side_left, S::top_side_right},
        {S::top_back_left, S::top_back_right}, {S::left_wide, S::right_wide}, {S::lfe2, {}}};
    for (const auto& group : groups) {
        if (mask & 1U) {
            slots.emplace_back(OamdBedSlot{instance, group.first});
            if (group.second) slots.emplace_back(OamdBedSlot{instance, *group.second});
        }
        mask >>= 1;
    }
}

// Callers validate the format against their respective carrier.
inline void append_isf(std::vector<OamdSlot>& slots, unsigned format) {
    for (unsigned ring = 0; ring < isf_rings[format].size(); ++ring)
        for (unsigned n = 1; n <= isf_rings[format][ring]; ++n)
            slots.emplace_back(OamdIsfSlot{format, static_cast<OamdRing>(ring), n});
}

} // namespace ooa::detail
