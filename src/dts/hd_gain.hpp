// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cmath>

namespace ooa::dts {

// TS 102 114 D.11. The equal-power row uses the exact square root.
inline double downmix_magnitude(unsigned index) {
    if (index == 216) return std::sqrt(0.5);
    const double db = index < 60 ? index * 0.5 - 60 : index < 120 ? index * 0.25 - 45 : index * 0.125 - 30;
    return std::pow(10.0, db / 20);
}

} // namespace ooa::dts
