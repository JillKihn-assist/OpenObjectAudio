// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>

namespace ooa::detail {

inline double sn3d_factor(std::uint32_t n, std::uint32_t m) noexcept {
    double ratio = 1;
    for (std::uint32_t k = n - m + 1; k <= n + m; ++k) ratio /= k;
    return std::sqrt(ratio);
}

// Real N3D spherical harmonics at one direction in degrees, left and up.
// The caller supplies (top + 1)^2 scratch values for the associated
// Legendre polynomials and can request all ACNs or just a sparse subset.
class N3dBasis {
public:
    N3dBasis(std::uint32_t top, double azimuth, double elevation, std::span<double> scratch) noexcept
        : azimuth_(azimuth * std::numbers::pi / 180), stride_(top + 1), legendre_(scratch) {
        // P_n^m(sin elevation), without the Condon–Shortley phase.
        const double x = std::sin(elevation * std::numbers::pi / 180);
        const double s = std::sqrt((1 - x) * (1 + x));
        double diagonal = 1;
        for (std::uint32_t m = 0; m <= top; ++m) {
            if (m > 0) diagonal *= (2.0 * m - 1) * s;
            scratch[m * stride_ + m] = diagonal;
            if (m < top) scratch[(m + 1) * stride_ + m] = x * (2.0 * m + 1) * diagonal;
            for (std::uint32_t n = m + 2; n <= top; ++n)
                scratch[n * stride_ + m] = ((2.0 * n - 1) * x * scratch[(n - 1) * stride_ + m] -
                                            (n + m - 1.0) * scratch[(n - 2) * stride_ + m]) / (n - m);
        }
    }

    double operator()(std::uint32_t order, std::int32_t degree) const noexcept {
        const auto m = static_cast<std::uint32_t>(std::abs(degree));
        const double angle = degree > 0   ? std::numbers::sqrt2 * std::cos(m * azimuth_)
                             : degree < 0 ? std::numbers::sqrt2 * std::sin(m * azimuth_)
                                          : 1.0;
        return std::sqrt(2.0 * order + 1) * sn3d_factor(order, m) * legendre_[order * stride_ + m] * angle;
    }

private:
    double azimuth_;
    std::uint32_t stride_;
    std::span<const double> legendre_;
};

} // namespace ooa::detail
