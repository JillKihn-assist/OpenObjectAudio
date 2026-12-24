// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "tns.hpp"
#include "windows.hpp"

#include <ooa/bit_reader.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace ooa::aac {

inline unsigned read(BitReader& bits, unsigned width = 1) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw std::string_view{"truncated AAC-LC element"};
    return static_cast<unsigned>(value);
}

struct Windows {
    Sequence sequence{};
    bool kbd{};
    unsigned bands{}, groups{1};
    std::array<unsigned, 8> group_length{};
    std::span<const std::uint16_t> offsets{};
    unsigned length{};
};

struct Band {
    unsigned book{};
    // Ordinary scale factor, PNS noise energy or intensity position, in quarter steps.
    int scale{};
};

struct Channel {
    Windows windows;
    std::array<Band, 8 * 15> bands{}; // Group-major, stride windows.bands.
    Spectrum spectrum{};             // Rescaled, in transform order.
    Tns tns{};
};

Windows read_windows(BitReader& bits, unsigned rate_index);
void read_channel(BitReader& bits, unsigned rate_index, const Windows* common, bool right, Channel& out);

} // namespace ooa::aac
