// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>

namespace ooa::detail {
// TS 103 420 Table 11b. Ring order is middle, upper, lower, zenith.
inline constexpr std::array<std::array<unsigned, 4>, 6> isf_rings{{
    {3, 1, 0, 0}, {5, 3, 0, 0}, {7, 3, 0, 0},
    {9, 5, 0, 0}, {7, 5, 3, 0}, {15, 9, 5, 1}
}};
} // namespace ooa::detail
