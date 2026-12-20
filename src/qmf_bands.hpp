// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <span>

namespace ooa {

// Start subbands shared by TS 103 420 Table 54 and TS 103 190-2 Table 28.
// The codecs signal the band counts in opposite order.
inline std::span<const int> band_starts(std::size_t count) {
    static constexpr int one[]{0};
    static constexpr int three[]{0, 3, 14};
    static constexpr int five[]{0, 1, 3, 9, 23};
    static constexpr int seven[]{0, 1, 2, 4, 8, 14, 23};
    static constexpr int nine[]{0, 1, 2, 3, 5, 7, 9, 14, 23};
    static constexpr int twelve[]{0, 1, 2, 3, 4, 6, 8, 11, 14, 18, 23, 35};
    static constexpr int fifteen[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 14, 18, 23, 35};
    static constexpr int twenty_three[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
                                       14, 16, 18, 20, 23, 26, 30, 35, 41, 48};
    switch (count) {
        case 1: return one;
        case 3: return three;
        case 5: return five;
        case 7: return seven;
        case 9: return nine;
        case 12: return twelve;
        case 15: return fifteen;
        case 23: return twenty_three;
        default: return {};
    }
}

} // namespace ooa
