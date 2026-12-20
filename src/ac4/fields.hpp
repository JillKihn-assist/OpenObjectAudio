// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <limits>

namespace ooa::ac4 {

// §4.2.2. On continuation the next digit starts after all shorter encodings.
inline bool variable_bits(BitReader& bits, unsigned width, unsigned bias, unsigned& result) noexcept {
    std::uint64_t value{}, group{};
    while (bits.read(width + 1, group)) {
        value += group >> 1;
        if (value > std::numeric_limits<unsigned>::max() - bias) return false;
        if ((group & 1) == 0) {
            result = static_cast<unsigned>(value) + bias;
            return true;
        }
        value = (value + 1) << width;
    }
    return false;
}

} // namespace ooa::ac4
