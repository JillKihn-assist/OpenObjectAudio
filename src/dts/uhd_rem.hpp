// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "spatial_codes.hpp"
#include "uhd_fields.hpp"
#include "uhd_layout.hpp"

#include <ooa/dts_uhd_objects.hpp>

#include <bit>
#include <string_view>

namespace ooa::dts {

// §5.2.2.1. UHD reserves zero for silence. The positive codes share
// the HD gain grid, including the equal-power coefficient at index 54.
inline double uhd_gain(unsigned code, std::string_view error = "invalid_dts_uhd_object_gain") {
    if (code > 60) throw error;
    return code ? gain_q15(code) / 32768.0 : 0.0;
}

// Table 7-36. An ACE header may have two interpretations. Defer
// destination speaker validation until the header has been selected.
inline void read_rem(BitReader& bits, unsigned count, bool channel_based, DtsUhdRem& output,
                     bool defer_layout = false) {
    using namespace std::string_view_literals;
    constexpr auto truncated = "short_dts_uhd_object_metadata"sv;
    const auto read = [&](unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw truncated;
        return static_cast<unsigned>(value);
    };
    output.share = channel_based && read(1);
    const unsigned sets = read(2) + 1;
    output.matrices.reserve(sets);
    for (unsigned i = 0; i < sets; ++i) {
        const bool signed_coefficients = read(1);
        const auto mask = variable(bits, {12, 16, 20, 32}, false);
        if (!mask) throw truncated;
        if (*mask & uhd_lfe_bits) throw "invalid_dts_uhd_rem_channel_mask"sv;
        if (!uhd_layout_detail::valid_mask(*mask)) throw "invalid_dts_uhd_channel_mask"sv;
        auto& matrix = output.matrices.emplace_back();
        matrix.layout = uhd_layout_detail::expand(*mask).layout;
        const auto width = static_cast<unsigned>(matrix.layout.size());
        if (!defer_layout && !validate_layout(matrix.layout, LayoutPurpose::source_description))
            throw "unsupported_dts_uhd_speaker"sv;
        matrix.extend = read(1);
        for (unsigned input = 0; input < count; ++input) {
            for (auto flags = read(width); flags; flags &= flags - 1) {
                const auto index = static_cast<unsigned>(std::countr_zero(flags));
                const double sign = signed_coefficients && read(1) ? -1.0 : 1.0;
                const auto gain = uhd_gain(read(6), "invalid_dts_uhd_rem_coefficient"sv);
                matrix.terms.push_back({input, index, sign * gain});
            }
        }
    }
}
} // namespace ooa::dts
