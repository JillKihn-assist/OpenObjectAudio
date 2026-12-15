// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/cpp_export.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ooa {

// Physical right-handed geometry: x right, y front, z up; one shared distance unit.
// This is separate from ADM's perceptual Cartesian/cube metadata representation.
struct CartesianPosition {
    double x{};
    double y{};
    double z{};
};

// Degrees: azimuth positive to the left, elevation positive up (ITU-R BS.2051).
struct PolarPosition {
    double azimuth{};
    double elevation{};
    double distance{1.0};
};

OOA_CPP_PUBLIC bool is_valid(CartesianPosition position) noexcept;
OOA_CPP_PUBLIC bool is_valid(PolarPosition position) noexcept;
OOA_CPP_PUBLIC std::optional<CartesianPosition> to_cartesian(PolarPosition position) noexcept;
// At the origin the canonical result is {0, 0, 0}; at a pole azimuth is zero.
OOA_CPP_PUBLIC std::optional<PolarPosition> to_polar(CartesianPosition position) noexcept;

enum class SpeakerRole {
    front_left, front_right, centre, lfe,
    surround_left, surround_right,
    side_left, side_right, rear_left, rear_right,
    top_front_left, top_front_right,
    top_side_left, top_side_right,
    top_middle_left, top_middle_right,
    top_rear_left, top_rear_right, top_centre,
    custom,
    back_centre, front_left_of_centre, front_right_of_centre,
    surround_direct_left, surround_direct_right,
    wide_left, wide_right, top_front_centre,
    top_surround_left, top_surround_right, // E-AC-3 Lvs/Rvs.
    lfe2,
    top_rear_centre, bottom_front_centre, bottom_front_left, bottom_front_right
};

struct Speaker {
    SpeakerRole role{SpeakerRole::custom};
    // Named source channels may carry only a role. Directional output speakers
    // and custom channels require a position. LFE placement is optional.
    std::optional<PolarPosition> position;
    // Positive and unique for custom speakers; zero for named roles.
    std::uint32_t custom_id{};
};

using SpeakerLayout = std::vector<Speaker>;

enum class LayoutPreset {
    stereo,                 // ITU A: 0+2+0, 2 channels
    surround_5_1,           // ITU B: 0+5+0 with LFE, 6 channels
    itu_2_5_0,              // ITU C: 2+5+0 with LFE, top front, 8 channels
    surround_5_1_2_top_side, // OOA geometry using U+090/U-090, 8 channels
    surround_7_1_2_top_side // OOA geometry using U+090/U-090, 10 channels
};

OOA_CPP_PUBLIC SpeakerLayout make_layout(LayoutPreset preset);

enum class LayoutError {
    none, empty, invalid_identity, duplicate_identity,
    missing_position, invalid_position
};

struct LayoutValidation {
    LayoutError error{LayoutError::none};
    std::size_t speaker_index{};
    explicit operator bool() const noexcept { return error == LayoutError::none; }
};

enum class LayoutPurpose { rendering_target, source_description };

OOA_CPP_PUBLIC LayoutValidation validate_layout(std::span<const Speaker> layout,
    LayoutPurpose purpose = LayoutPurpose::rendering_target) noexcept;

enum class MappingError {
    none, invalid_source, invalid_target, channel_count_mismatch,
    missing_identity, geometry_mismatch
};

struct ChannelPermutation {
    MappingError error{MappingError::none};
    // output[target_channel] = input[source_for_target[target_channel]].
    std::vector<std::size_t> source_for_target;
    explicit operator bool() const noexcept { return error == MappingError::none; }
};

// Worker/setup operation. A pure channel reorder requires identical identities
// and directional speaker positions (relative Cartesian tolerance 1e-9).
// LFE routing uses its identity independently of physical subwoofer placement.
// Downmixing or rendering onto different geometry belongs to a renderer.
OOA_CPP_PUBLIC ChannelPermutation make_channel_permutation(std::span<const Speaker> source,
    std::span<const Speaker> target);

} // namespace ooa
