// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <array>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

struct AsfSpectrum {
    std::string_view error{};
    std::size_t consumed_bits{}; // Ends before substream fill and byte alignment.
    std::array<unsigned, 2> max_sfb{}; // First window group of each track.
    // Scaled MDCT blocks in time order, each occupying its full transform
    // length. Centre in [0] for mono, left and right in [0] and [1] for stereo.
    std::array<std::vector<unsigned>, 2> block_lengths{};
    std::array<std::vector<double>, 2> lines{};
};

// One Part 1 SIMPLE/ASF frame. Supply the inspected audio_size byte
// range at rate_factor = rate_fraction = 1. Overlap belongs to synthesis.
[[nodiscard]] AsfSpectrum decode_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                                    std::span<const std::uint8_t> audio_data);

} // namespace ooa::ac4
