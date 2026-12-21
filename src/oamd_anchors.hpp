// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace ooa::detail {
// TS 103 420 V1.2.1 Tables 15–16 and TS 103 190-2 V1.3.1 Tables 107–108.
// The two formats share code values. Screen mapping is renderer-specific.
inline constexpr double oamd_distance_factors[]{
    1.1, 1.3, 1.6,  2.0,  2.5,  3.2,  4.0,  5.0,
    6.3, 7.9, 10.0, 12.6, 15.8, 20.0, 25.1, 50.1};
inline constexpr double oamd_depth_exponents[]{.25, .5, 1, 2};
} // namespace ooa::detail
