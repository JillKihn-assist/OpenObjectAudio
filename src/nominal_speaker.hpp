// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

namespace ooa::detail {

// Named loudspeaker presets and role-only beds share one set of directions.
// A codec with a different reference geometry can supply its own positions.
constexpr Speaker nominal_speaker(SpeakerRole role) noexcept {
    using enum SpeakerRole;
    const auto at = [role](double azimuth, double elevation = 0.) {
        return Speaker{role, PolarPosition{azimuth, elevation, 1.}, 0};
    };
    switch (role) {
    case front_left: return at(30);
    case front_right: return at(-30);
    case centre: return at(0);
    case front_left_of_centre: return at(15);
    case front_right_of_centre: return at(-15);
    case wide_left: return at(60);
    case wide_right: return at(-60);
    case side_left: return at(90);
    case side_right: return at(-90);
    case surround_left: return at(110);
    case surround_right: return at(-110);
    case rear_left: return at(135);
    case rear_right: return at(-135);
    case back_centre: return at(180);
    case top_front_left: return at(30, 30);
    case top_front_right: return at(-30, 30);
    case top_side_left: return at(90, 30);
    case top_side_right: return at(-90, 30);
    case top_rear_left: return at(135, 30);
    case top_rear_right: return at(-135, 30);
    case top_front_centre: return at(0, 45);
    case top_rear_centre: return at(180, 45);
    case bottom_front_centre: return at(0, -30);
    case bottom_front_left: return at(45, -30);
    case bottom_front_right: return at(-45, -30);
    case top_middle_left: return at(90, 45);
    case top_middle_right: return at(-90, 45);
    case top_centre: return at(0, 90);
    default: return {role, std::nullopt, 0};
    }
}

inline std::optional<PolarPosition> bed_direction(const Speaker& channel, SpeakerRole role) noexcept {
    return channel.position ? channel.position : nominal_speaker(role).position;
}

} // namespace ooa::detail
