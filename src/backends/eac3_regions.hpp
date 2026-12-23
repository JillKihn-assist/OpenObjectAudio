// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_header.hpp"

#include <ooa/bit_reader.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace ooa::eac3 {

struct Region {
    int block_index{}; // -1 for auxiliary user bits.
    std::size_t bit_offset{};
    std::size_t bit_count{};
};

// Source-ordered replacements for the private PCM packet. width includes
// any borrowed source bits appended after the MSB-first value.
struct Expansion {
    std::size_t offset{};
    unsigned remove{}, width{}, value{};
    std::optional<BitRange> raw{};
};

// All bit positions are relative to the syncword in the normalized source.
struct Regions {
    std::array<Region, 7> fields{}; // One possible skip per block, then aux.
    std::size_t count{};
    std::array<std::array<std::optional<std::uint8_t>, 2>, 6> dynrng{}; // [block][programme]
    // Two frame edits plus SPX and coupling grouping, one coordinate set,
    // phase flags and fast gains per block.
    std::array<Expansion, 2 + 5 * 6> expansions{};
    std::size_t expansion_count{};
    std::size_t audio_end{}; // First bit after the last mantissa.
};

enum class ParseStatus { ok, invalid, unsupported };

// Requires a complete big-endian syncframe and its successfully parsed BSI.
// Only successful parsing commits the regions. CRC belongs to the caller.
[[nodiscard]] ParseStatus parse_regions(std::span<const std::uint8_t> normalized,
                                        const Header& header, Regions& out) noexcept;

} // namespace ooa::eac3
