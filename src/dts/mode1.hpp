// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>

namespace ooa::dts {

inline bool mode1_prefix(const DtsXllFrame& frame) {
    return frame.aligned_tail_word >> 4 == 0xf14000d;
}

struct Mode1Point {
    unsigned azimuth{}, elevation{};
    bool auxiliary{};
    // C, L, R, LFE, Lsr, Rsr, Lss, Rss. Zero means no contribution.
    std::array<unsigned, 8> fold_codes{};
};

struct Mode1Layer {
    unsigned bits{}, segments{};
    std::array<std::array<std::int32_t, 512>, 4> pcm{}; // Aligned to signed 24-bit.
};

struct Mode1Result {
    std::string_view error{};
    unsigned count{};
    std::array<Mode1Point, 4> points{};
    std::array<unsigned, 4> height_codes{}; // TFL, TFR, TBL, TBR into L, R, Lsr, Rsr.
    Mode1Layer objects{}, heights{};
};

// Explicit two-layer profile. Use the XLL descriptor and ExSS from the same AU.
[[nodiscard]] Mode1Result decode_mode1(const DtsXllFrame& frame,
                                       std::span<const std::uint8_t> exss) noexcept;

} // namespace ooa::dts
