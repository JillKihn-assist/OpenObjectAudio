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

template <std::size_t N>
struct HdLayer {
    unsigned bits{}, segments{};
    std::array<std::array<std::int32_t, 512>, N> pcm{}; // Aligned to signed 24-bit.
};

struct HdObjects {
    static constexpr unsigned max_points = 5;
    std::string_view error{};
    unsigned count{}, bed_channels{};
    unsigned declarations{}, position_mask{};
    DtsHdFold fold{};
    // Indexed by first-layer waveform, independently of declaration order.
    std::array<HdPoint, max_points> points{};
    std::array<unsigned, 4> height_codes{}; // TFL, TFR, TBL, TBR into L, R, Lsr, Rsr.
    HdLayer<max_points> objects{};
    HdLayer<4> heights{};

    bool positional(unsigned i) const noexcept { return (position_mask & (1u << i)) != 0; }
    bool has_heights() const noexcept { return bed_channels == 8; }
    bool independent_modes() const noexcept { return declarations == 5; }
    bool expanded() const noexcept { return fold == DtsHdFold::components || independent_modes(); }
    bool mode1_v1() const noexcept { return has_heights() && !expanded() && fold == DtsHdFold::explicit_rows; }
};

// Use the XLL descriptor and ExSS bytes from the same AU.
[[nodiscard]] HdObjects decode_hd_objects(const DtsXllFrame& frame,
                                          std::span<const std::uint8_t> exss) noexcept;

} // namespace ooa::dts
