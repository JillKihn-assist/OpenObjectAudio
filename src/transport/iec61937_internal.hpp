// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/iec61937.hpp>

namespace ooa::detail {

// IEC 61937-1 §6.3 reserves four zero subframes after the payload.
inline constexpr std::size_t iec61937_overhead = 8 + 8; // Preamble and gap in bytes.

// Callers bound the payload to the repetition period less iec61937_overhead.
inline Iec61937Burst pack_iec61937_be(std::span<const std::uint8_t> payload,
                                     std::uint32_t rate_hz, std::uint16_t channels,
                                     std::uint16_t frames, std::uint16_t pc, std::uint16_t pd) {
    Iec61937Burst burst{{}, rate_hz, channels, frames, pc, pd};
    auto& bytes = burst.bytes;
    bytes.resize(std::size_t{frames} * channels * 2);
    const auto write_word = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::uint8_t>(value);
        bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    write_word(0, 0xf872);
    write_word(2, 0x4e1f);
    write_word(4, pc);
    write_word(6, pd);
    // The final byte of an odd-length payload occupies the MSB of its word.
    for (std::size_t i = 0; i < payload.size(); ++i)
        bytes[8 + (i ^ 1U)] = payload[i];
    return burst;
}

} // namespace ooa::detail
