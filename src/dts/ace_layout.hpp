// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

namespace ooa::dts::ace {

// The declared presentation in activity-mask order, with each left channel
// preceding its right partner. ACE payloads are grouped by stream type.
[[nodiscard]] SpeakerLayout read_layout(std::span<const std::uint8_t> metadata,
                                        unsigned mono_count, unsigned stereo_count, unsigned lfe_count);

struct Packet;
struct ChannelOrder {
    std::vector<std::optional<SpeakerRole>> coded_roles;
    std::vector<std::size_t> source_for_output; // Empty keeps coded order.
};

// Use the sync packet's validated declaration. A supplied order maps
// coded planes onto speakers and requests output in declaration order.
[[nodiscard]] ChannelOrder channel_order(const Packet& sync, std::span<const Speaker> source = {});

} // namespace ooa::dts::ace
