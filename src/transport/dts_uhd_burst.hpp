// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/uhd_framer.hpp"
#include <ooa/iec61937.hpp>
#include <bit>

namespace ooa::iec {

struct UhdSequence {
    unsigned channels, count, delay_factor;
    bool fefe{};

    bool valid() const {
        return (channels == 2 || channels == 8) && std::has_single_bit(count) && count <= 8 &&
               std::has_single_bit(delay_factor) && delay_factor <= 8;
    }

    // IEC 61937-5 AMD1 Table 7. DelayFactor uses the reverse exponent.
    std::uint8_t control(unsigned index) const {
        return static_cast<std::uint8_t>((std::countr_zero(count) << 5) | (index << 2) |
                                         (3 - std::countr_zero(delay_factor)));
    }

    std::string_view pack(const dts::UhdUnit& unit, std::span<const std::uint8_t> au,
                          std::vector<Iec61937Burst>& bursts) const;
};

} // namespace ooa::iec
