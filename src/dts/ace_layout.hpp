// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

namespace ooa::dts::ace {

struct Format;

// Independent declarations can distinguish the two full-mix header forms.
// The MP4 mask also distinguishes elevations that share an OOA role.
struct LayoutHint {
    std::uint32_t channel_mask{};
    std::span<const SpeakerRole> source{};
};

// The declared presentation in activity-mask order, with each left channel
// preceding its right partner. ACE payloads are grouped by stream type.
[[nodiscard]] SpeakerLayout read_layout(std::span<const std::uint8_t> metadata,
                                        Format& format, LayoutHint hint = {});

struct Packet;
struct ChannelOrder {
    std::vector<std::optional<SpeakerRole>> coded_roles;
    std::vector<std::size_t> source_for_output; // Empty keeps coded order.
};

// Use the sync packet's validated declaration. A supplied order maps
// coded planes onto speakers and requests output in declaration order.
[[nodiscard]] ChannelOrder channel_order(const Packet& sync, std::span<const SpeakerRole> source = {});

} // namespace ooa::dts::ace
