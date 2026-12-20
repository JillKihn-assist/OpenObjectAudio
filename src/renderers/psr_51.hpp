// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_hull.hpp"

namespace ooa::detail {

// Point amplitudes before normalization, output L R C Ls Rs.
OOA_PSR_INLINE [[nodiscard]] inline std::array<double, 5> psr_51_raw(psr::Vector p, psr::RayHint* hint = nullptr) noexcept {
    using namespace psr;
    // ETSI TS 103 584, Table 3 and §6.3.2.1. Tables 34 and 60 have
    // identical folds, so the two hemispheres share the same 15 triangles.
    enum Vertex { L, R, C, Ls, Rs, front_l, front_r, rear_l, rear_r };
    static constexpr std::array upper{Vector{.5, .5, h}, Vector{.5, -.5, h}, Vector{-.5, .5, h}, Vector{-.5, -.5, h}};
    static constexpr auto hull = make_hull<7 + 2 * 4>(hemisphere(equator5, upper));
    p.z = std::abs(p.z);
    const auto gains = hull.pan(p, hint);

    // §6.5.2 and Tables 34, 60. Convert -0.4576 dB and -10 dB to
    // amplitude before adding the virtual contributions to the direct ones.
    constexpr double same = 0.948680557214704, opposite = 0.31622776601683794;
    return std::array<double, 5>{
        gains[L] + gains[front_l], gains[R] + gains[front_r], gains[C],
        gains[Ls] + same * gains[rear_l] + opposite * gains[rear_r],
        gains[Rs] + same * gains[rear_r] + opposite * gains[rear_l],
    };
}

[[nodiscard]] inline auto psr_51_gains(psr::Vector p) noexcept {
    return psr::normalized<6>(psr_51_raw(p));
}

[[nodiscard]] inline auto psr_51_gains(double azimuth_deg, double elevation_deg) noexcept {
    return psr_51_gains(psr::direction(azimuth_deg, elevation_deg));
}

} // namespace ooa::detail
