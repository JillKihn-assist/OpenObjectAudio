// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

namespace ooa::ac4 {

struct AsfSpectrum {
    std::string_view error{};
    std::size_t consumed_bits{}; // Ends before substream fill and byte alignment.
    unsigned max_sfb{};
    std::vector<double> lines{}; // Centre, scaled MDCT coefficients at the internal frame length.
};

// One Part 1 SIMPLE/ASF long block. Supply the inspected audio_size byte
// range at rate_factor = rate_fraction = 1. Overlap belongs to synthesis.
[[nodiscard]] AsfSpectrum decode_mono_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                                         std::span<const std::uint8_t> audio_data);

} // namespace ooa::ac4
