// SPDX-License-Identifier: Apache-2.0
// The ten native speaker layouts of the self-written cfg0 room stream
// (tests/c_api_room.ec3): where its two top-back beds arrive and with which
// routing gain under the default profile. Every other speaker stays silent.
#pragma once

#include <ooa/ooa.h>

#include <array>
#include <cstdint>
#include <numbers>
#include <string_view>

namespace room {

struct Layout {
    std::string_view name;
    std::uint32_t preset, channels;
    std::array<std::uint32_t, 16> roles;
    unsigned left, right;
    float gain;
};

constexpr float fold = std::numbers::sqrt2_v<float> / 2;
constexpr std::array layouts{
    Layout{"2_0", OOA_STEREO, 2, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT}, 0, 1, .5f},
    Layout{"5_1", OOA_5_1, 6, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                               OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT}, 4, 5, fold},
    Layout{"5_1_2", OOA_5_1_2_TOP_SIDE, 8, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                            OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT,
                                            OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT}, 6, 7, fold},
    Layout{"7_1", OOA_7_1, 8, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                               OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT}, 4, 5, fold},
    Layout{"7_1_2", OOA_7_1_2_TOP_SIDE, 10, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                             OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                             OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT}, 8, 9, fold},
    Layout{"5_1_4", OOA_5_1_4, 10, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                                    OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}, 8, 9, 1.f},
    Layout{"7_1_4", OOA_7_1_4, 12, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT},
           10, 11, 1.f},
    Layout{"7_1_6", OOA_7_1_6, 14, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT,
                                    OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}, 12, 13, 1.f},
    Layout{"9_1_4", OOA_9_1_4, 14, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_WIDE_LEFT, OOA_WIDE_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                                    OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}, 12, 13, 1.f},
    Layout{"9_1_6", OOA_9_1_6, 16, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_WIDE_LEFT, OOA_WIDE_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                                    OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT},
           14, 15, 1.f},
};

} // namespace room
