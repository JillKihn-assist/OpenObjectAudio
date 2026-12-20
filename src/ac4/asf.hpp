// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <array>

namespace ooa::ac4 {

struct AsfSpectrum {
    std::string_view error{};
    std::size_t consumed_bits{}; // Ends before substream fill and byte alignment.
    std::array<unsigned, 2> max_sfb{};
    // Scaled MDCT coefficients at the internal frame length. Centre in [0]
    // for mono, left and right in [0] and [1] for stereo.
    std::array<std::vector<double>, 2> lines{};
};

// One Part 1 SIMPLE/ASF full block. Supply the inspected audio_size byte
// range at rate_factor = rate_fraction = 1. Overlap belongs to synthesis.
[[nodiscard]] AsfSpectrum decode_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                                    std::span<const std::uint8_t> audio_data);

} // namespace ooa::ac4
