// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include "crc.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace ooa::dts {

// ETSI TS 103 491 V1.2.1 §5.2.3.1. Prefixes 0, 10, 110, 111 select
// consecutive ranges. Each preceding range contributes its full capacity.
inline std::optional<unsigned> variable(BitReader& bits, std::array<unsigned, 4> widths) noexcept {
    unsigned offset = 0;
    unsigned tier = 0;
    std::uint64_t value;
    while (tier < 3) {
        if (!bits.read(1, value)) return {};
        if (!value) break;
        offset += 1U << widths[tier];
        ++tier;
    }
    if (!bits.read(widths[tier], value)) return {};
    return offset + static_cast<unsigned>(value);
}

enum class UhdMix { full_channel, general };

struct UhdFtoc {
    bool sync{};
    std::size_t size{}, required{};
    std::string_view error{};
};

// §6.4.3–6.4.6. Bound all subsequent reads to the declared FTOC, excluding
// its CRC. Only full-channel predictive frames omit the checksum.
inline UhdFtoc read_ftoc(std::span<const std::uint8_t> bytes, BitReader& bits,
                         UhdMix mix, bool initialized) noexcept {
    std::uint64_t word;
    if (!bits.read(32, word)) return {.required = 4};
    const bool sync = word == 0x40411bf2;
    if (!sync && word != 0x71c442e8) return {.error = "invalid_dts_uhd_sync"};
    if (!sync && !initialized) return {.error = "dts_uhd_sync_required"};

    const auto length = variable(bits, {5, 8, 10, 12});
    if (!length) return {.required = 6}; // The length code fits in 15 bits.
    const auto size = *length + 1;
    if (bytes.size() < size) return {.required = size};
    const bool crc = sync || mix == UhdMix::general;
    const auto overhead = bits.position() + (crc ? 16 : 0);
    if (size * 8 < overhead || !bits.limit(size * 8 - overhead))
        return {.error = "short_dts_uhd_ftoc"};
    if (crc && !valid_crc(bytes.first(size))) return {.error = "dts_uhd_ftoc_crc"};
    if (sync) {
        std::uint64_t full;
        if (!bits.read(1, full)) return {.error = "short_dts_uhd_ftoc"};
        if (full != (mix == UhdMix::full_channel)) return {.error = "unsupported_dts_uhd_mix"};
    }
    return {.sync = sync, .size = size};
}

} // namespace ooa::dts
