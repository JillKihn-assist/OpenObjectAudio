// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cmath>

namespace ooa::dts {

// The angular grids share the signed half-degree convention of
// TS 103 491 §7.8.11.28, including the two surround positions.
inline double azimuth_degrees(unsigned code) {
    int q1 = std::min(357, 3 * static_cast<int>(code) - 360);
    if (q1 == 219 || q1 == -219) q1 += q1 > 0 ? 1 : -1;
    return 0.5 * q1;
}

inline double elevation_degrees(unsigned code) {
    return 0.5 * std::min(180, 3 * static_cast<int>(code) - 180);
}

// Positive Q15 gain grid, index 0 (-60 dB) through 60 (unity).
// UHD reserves index 0 for silence. HD fold codes start at 1.
inline int gain_q15(unsigned index) {
    if (index == 54) return 23170; // Equal power, 1/sqrt(2).
    const double db = index <= 15 ? 2.0 * index - 60 : index <= 30 ? index - 45.0 : 0.5 * index - 30;
    return static_cast<int>(std::lround(32768 * std::pow(10.0, db / 20)));
}

} // namespace ooa::dts
