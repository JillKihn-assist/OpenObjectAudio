// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <array>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

struct AsfSpectrum {
    static constexpr unsigned max_channels = 17; // 4-bit adaptive downmix count plus LFE.
    std::string_view error{};
    std::size_t consumed_bits{}; // End of spectral element, before any A-JOC control data or fill.
    std::array<unsigned, max_channels> max_sfb{}; // First window group of each channel.
    // Scaled MDCT blocks in time order, each occupying its full transform
    // length. Mono uses [0] for centre. Other modes use L, R, optional C,
    // Ls/Rs and the additional pair of table 88, then LFE if present.
    // Direct objects retain these element output slots without speakers.
    // Adaptive A-JOC uses matrix input order followed by the optional LFE.
    std::array<std::vector<unsigned>, max_channels> block_lengths{};
    std::array<std::vector<double>, max_channels> lines{};
};

// One SIMPLE/ASF element (Part 1 channels, Part 2 A-JOC downmix or
// direct dynamic objects, whose optional LFE follows the element's planes).
// Supply the audio_size byte range of a complete codec frame with the codec
// rate index and the first transmission counter. Overlap belongs to synthesis.
[[nodiscard]] AsfSpectrum decode_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                                    std::span<const std::uint8_t> audio_data);

} // namespace ooa::ac4
