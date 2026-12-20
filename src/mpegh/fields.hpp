// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <array>

namespace ooa::mpegh {

// ISO/IEC 23003-3, escapedValue. Each all-ones digit contributes its
// full value and extends the field, up to and including the third digit.
inline bool escaped_value(BitReader& bits, std::array<unsigned, 3> widths, std::uint64_t& value) noexcept {
    value = 0;
    for (const auto width : widths) {
        std::uint64_t part{};
        if (!bits.read(width, part)) return false;
        value += part;
        if (part != (std::uint64_t{1} << width) - 1) break;
    }
    return true;
}

} // namespace ooa::mpegh
