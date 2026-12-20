// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <array>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

struct AsfSpectrum {
    static constexpr unsigned max_channels = 6;
    std::string_view error{};
    std::size_t consumed_bits{}; // Ends before substream fill and byte alignment.
    std::array<unsigned, max_channels> max_sfb{}; // First window group of each channel.
    // Scaled MDCT blocks in time order, each occupying its full transform
    // length. Mono uses [0] for centre. Other modes use the applicable
    // prefix of L, R, C, Ls, Rs, LFE. Unused planes stay empty.
    std::array<std::vector<unsigned>, max_channels> block_lengths{};
    std::array<std::vector<double>, max_channels> lines{};
};

// One Part 1 SIMPLE/ASF frame. Supply the inspected audio_size byte
// range at rate_factor = rate_fraction = 1. Overlap belongs to synthesis.
[[nodiscard]] AsfSpectrum decode_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                                    std::span<const std::uint8_t> audio_data);

} // namespace ooa::ac4
