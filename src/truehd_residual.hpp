// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

namespace ooa::detail {

// One MLP residual, before prediction. huff_lsbs includes the implicit zero bits.
// The prefix trees and centring were checked with unfiltered mono TrueHD blocks.
[[nodiscard]] inline bool read_truehd_residual(BitReader& bits, unsigned codebook,
                                             unsigned huff_lsbs, unsigned quant_step,
                                             int huff_offset, std::int32_t& residual) noexcept {
    if (codebook > 3 || huff_lsbs > 31 || quant_step > 15 ||
        huff_offset < -16384 || huff_offset > 16383)
        return false;
    auto cursor = bits;
    int high = 0;
    if (codebook) {
        if (huff_lsbs > 24 || huff_lsbs < quant_step) return false;
        // Prefix 1 selects the central 4, 2 or 1 symbols. Prefixes 00 and 01
        // select a unary distance of 1..7 below or above this interval.
        const unsigned index_bits = 3 - codebook;
        const int count = 1 << index_bits;
        std::uint64_t value;
        if (!cursor.read(1, value)) return false;
        if (value) {
            if (!cursor.read(index_bits, value)) return false;
            high = static_cast<int>(value);
        } else {
            if (!cursor.read(1, value)) return false;
            const bool above = value != 0;
            int distance = 0;
            do {
                if (++distance > 7 || !cursor.read(1, value)) return false;
            } while (!value);
            high = above ? count - 1 + distance : -distance;
        }
        high -= count / 2;
    }

    // Fixed-width coding can reduce to an offset alone. Books 0 and 3 have
    // a single central symbol, so the low bits straddle its centre.
    const unsigned width = huff_lsbs > quant_step ? huff_lsbs - quant_step : 0;
    std::uint64_t low;
    if (!cursor.read(width, low)) return false;
    const auto scale = std::int64_t{1} << width;
    auto decoded = high * scale + static_cast<std::int64_t>(low) + huff_offset;
    if (codebook == 0 || codebook == 3) decoded -= scale / 2;
    residual = static_cast<std::int32_t>(decoded * (std::int64_t{1} << quant_step));
    bits = cursor;
    return true;
}

} // namespace ooa::detail
