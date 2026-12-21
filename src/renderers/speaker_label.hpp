// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/scene_frame.hpp>
#include <string_view>

namespace ooa::detail {

// System J and its 7.1.6, 9.1.4 and 9.1.6 extensions use U±045 and U±135.
constexpr std::string_view speaker_label(SpeakerRole role, bool system_j_tops) noexcept {
    using enum SpeakerRole;
    switch (role) {
    case front_left: return "M+030";
    case front_right: return "M-030";
    case centre: return "M+000";
    case lfe: return "LFE1";
    case surround_left: return "M+110";
    case surround_right: return "M-110";
    case side_left: return "M+090";
    case side_right: return "M-090";
    case rear_left: return "M+135";
    case rear_right: return "M-135";
    case top_front_left: return system_j_tops ? "U+045" : "U+030";
    case top_front_right: return system_j_tops ? "U-045" : "U-030";
    case top_side_left: return "U+090";
    case top_side_right: return "U-090";
    case top_rear_left: return system_j_tops ? "U+135" : "U+110";
    case top_rear_right: return system_j_tops ? "U-135" : "U-110";
    case wide_left: return "M+060";
    case wide_right: return "M-060";
    default: return {};
    }
}

} // namespace ooa::detail
