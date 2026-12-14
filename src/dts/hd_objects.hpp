// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>

namespace ooa::dts {

inline bool hd_object_prefix(const DtsXllFrame& frame) {
    return frame.aligned_tail_word >> 4 == 0xf14000d;
}

struct HdPoint {
    unsigned azimuth{}, elevation{};
    bool auxiliary{}, direct{};
    // Reference columns: C L R Ls Rs LFE or C L R LFE Lsr Rsr Lss Rss.
    std::array<unsigned, 8> fold_codes{};
    std::array<double, 8> gains{};
};

struct HdLayer {
    unsigned bits{}, segments{};
    std::array<std::array<std::int32_t, 512>, 4> pcm{}; // Aligned to signed 24-bit.
};

struct HdObjects {
    std::string_view error{};
    unsigned count{}, bed_channels{};
    bool positional{};
    std::array<HdPoint, 4> points{};
    std::array<unsigned, 4> height_codes{}; // TFL, TFR, TBL, TBR into L, R, Lsr, Rsr.
    HdLayer objects{}, heights{};

    bool has_heights() const noexcept { return bed_channels == 8; }
    bool mode1_v1() const noexcept { return has_heights() && !positional; }
};

// Use the XLL descriptor and ExSS bytes from the same AU.
[[nodiscard]] HdObjects decode_hd_objects(const DtsXllFrame& frame,
                                          std::span<const std::uint8_t> exss) noexcept;

} // namespace ooa::dts
