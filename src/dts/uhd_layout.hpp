// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

#include <algorithm>
#include <iterator>
#include <string_view>

namespace ooa::dts {

// TS 103 491 Tables 7-27 and 7-28. A mask bit names a singleton or a
// symmetric pair. The transport descriptor uses a different bit per speaker.
inline constexpr unsigned uhd_presets[] = {
    0x001, 0x002, 0x006, 0x00f, 0x01f, 0x84b, 0x02f, 0x802f,
    0x486b, 0x886b, 0x3fbfb, 0x003, 0x007, 0x843
};

inline constexpr unsigned uhd_lfe_bits = 0x1008; // Table 7-28, LFE1 and LFE2.

namespace uhd_layout_detail {
using enum SpeakerRole;

struct Group {
    SpeakerRole first;
    int azimuth, elevation;
    SpeakerRole second{custom};
};

inline constexpr Group groups[] = {
    {centre, 0, 0},
    {front_left, 30, 0, front_right},
    {surround_left, 110, 0, surround_right},
    {lfe, 0, 0},
    {back_centre, 180, 0},
    {top_front_left, 45, 45, top_front_right},
    {rear_left, 150, 0, rear_right},
    {top_front_centre, 0, 45},
    {top_centre, 0, 90},
    {front_left_of_centre, 15, 0, front_right_of_centre},
    {wide_left, 60, 0, wide_right},
    {side_left, 90, 0, side_right},
    {lfe2, 0, 0},
    {top_middle_left, 90, 45, top_middle_right},
    {top_rear_centre, 180, 45},
    {top_rear_left, 135, 45, top_rear_right},
    {bottom_front_centre, 0, -30},
    {bottom_front_left, 45, -30, bottom_front_right},
    {top_front_left, 45, 60, top_front_right},
    {top_rear_left, 135, 60, top_rear_right},
};

constexpr bool valid_mask(unsigned mask) noexcept {
    return mask && !(mask >> std::size(groups));
}

// ACE also needs the counts of coded singleton, stereo and LFE groups.
struct Channels {
    SpeakerLayout layout;
    unsigned mono{}, stereo{}, low{};
};

inline Channels expand(unsigned mask) {
    Channels channels;
    auto& [layout, mono, stereo, low] = channels;
    for (unsigned i = 0; i < std::size(groups); ++i) {
        if (!(mask & (1u << i))) continue;
        const auto& group = groups[i];
        if (group.first == lfe || group.first == lfe2) {
            layout.push_back({group.first, {}, 0});
            ++low;
            continue;
        }

        const double az = group.azimuth, el = group.elevation;
        layout.push_back({group.first, PolarPosition{az, el, 1}, 0});
        if (group.second == custom) {
            ++mono;
        } else {
            layout.push_back({group.second, PolarPosition{-az, el, 1}, 0});
            ++stereo;
        }
    }
    return channels;
}
} // namespace uhd_layout_detail

[[nodiscard]] inline SpeakerLayout uhd_layout(unsigned mask) {
    using namespace std::string_view_literals;
    if (!uhd_layout_detail::valid_mask(mask)) throw "invalid_dts_uhd_channel_mask"sv;
    auto layout = uhd_layout_detail::expand(mask).layout;
    // Front and rear pairs at 45° and 60° share roles and cannot coexist.
    if (!validate_layout(layout, LayoutPurpose::source_description)) throw "unsupported_dts_uhd_speaker"sv;
    return layout;
}

// Exclusions identify a set of outputs, without a signal per channel.
// When both height tiers of a role are excluded, a role-only entry
// matches that output at either elevation. LFE is never a point feed.
[[nodiscard]] inline SpeakerLayout uhd_exclusions(unsigned mask) {
    const auto channels = uhd_layout_detail::expand(mask & ~uhd_lfe_bits);
    SpeakerLayout excluded;
    for (const auto& speaker : channels.layout) {
        const auto prior = std::ranges::find(excluded, speaker.role, &Speaker::role);
        if (prior == excluded.end()) excluded.push_back(speaker);
        else prior->position.reset();
    }
    return excluded;
}

// Table B-5, one bit per speaker. Zero indicates an unrepresentable layout.
[[nodiscard]] std::uint32_t uhd_channel_mask(std::span<const Speaker> speakers) noexcept;

} // namespace ooa::dts
