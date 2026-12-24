// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_allocation.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace ooa::eac3 {

struct Region {
    int block_index{}; // -1 for auxiliary user bits.
    std::size_t bit_offset{};
    std::size_t bit_count{};
};

struct TransientInfo {
    unsigned location{}, length{}; // transprocloc (four-sample units), transproclen (samples).
};

// All bit positions are relative to the syncword in the normalized source.
struct Regions {
    std::array<Region, 7> fields{}; // One possible skip per block, then aux.
    std::size_t count{};
    std::array<std::array<std::optional<std::uint8_t>, 2>, 6> dynrng{}; // [block][programme]
    std::array<std::optional<TransientInfo>, 6> transient{}; // [1..fbw]
    std::size_t audio_end{}; // First bit after the last mantissa.
};

enum class ParseStatus { ok, invalid, unsupported };

// Absolute transform bin indices. AHT codes all six blocks in block zero.
struct BlockChannel {
    unsigned begin{}, end{};
    Bins exponents{}, bap{};
    bool aht{}, short_block{}, dither{};
};

// Raw per-band codes. Enhanced coupling uses the five-bit amplitude alone.
struct CouplingCoordinate {
    unsigned master{}, exponent{}, mantissa{};
    unsigned ecplamp{};
};

struct Coupling {
    bool enhanced{};
    std::array<bool, 6> active{};
    unsigned count{};
    std::array<unsigned, 22> widths{};
    bool phase_enabled{}; // Standard stereo coupling only.
    std::array<bool, 18> phase{}; // Retained when reusing coordinates.
    std::array<std::array<CouplingCoordinate, 22>, 6> coords{};
};

// §E.2.6.4.2.1. Reused coordinates retain the original blend geometry.
struct SpxCoordinate {
    unsigned master{}, exponent{}, mantissa{};
    unsigned blend{}, center_bin{}, end_bin{};
};

struct SpxChannel {
    std::optional<unsigned> attenuation{};
    std::array<SpxCoordinate, 18> coords{};
};

struct SpectralExtension {
    std::array<bool, 6> active{};
    unsigned count{}, copy_bin{}, start_bin{}, end_bin{};
    std::array<unsigned, 18> widths{};
    std::array<SpxChannel, 6> channel{};
};

// Channel 0 is coupling, 1..fbw are full-band in coded order. An optional
// LFE uses index fbw+1. Coordinates include any reuse from preceding blocks.
struct AudioBlock {
    unsigned index{}, fbw{}, channels{};
    std::array<BlockChannel, 7> channel{};
    Coupling cpl{};
    SpectralExtension spx{};
    std::array<bool, 4> rematrix{};
};

} // namespace ooa::eac3
