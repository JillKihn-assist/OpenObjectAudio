// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "sample_interpolation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace ooa::detail {

// The fraction a in [0, 1] that an animated IAMF parameter reaches at sample
// n of a subblock running from begin to end (IAMF section 7.5). Linear: a
// moves with n. Bezier: the time of the curve is itself a quadratic Bezier
// through begin, control and end, solved for a; written as
// x / (c + sqrt(c^2 + (d - 2c) x)), with x, c and d counted from begin, it is
// the root of section 7.5.3 without cancellation, also when its alpha is zero.
// The radicand is a weighted average of c^2 and (d - c)^2. Forming each
// distance in samples preserves short spans and the remaining time near end.
inline double iamf_linear_fraction(std::int64_t begin, std::int64_t end, std::int64_t n) noexcept {
    if (n <= begin || end <= begin) return n <= begin ? 0.0 : 1.0;
    if (n >= end) return 1.0;
    return double(sample_distance(begin, n)) / double(sample_distance(begin, end));
}

inline double iamf_bezier_fraction(std::int64_t begin, std::int64_t control, std::int64_t end, std::int64_t n) noexcept {
    if (n <= begin || end <= begin) return n <= begin ? 0.0 : 1.0;
    if (n >= end) return 1.0;
    control = std::clamp(control, begin, end);
    const double x = double(sample_distance(begin, n)), d = double(sample_distance(begin, end));
    const double c = double(sample_distance(begin, control)), c_remaining = double(sample_distance(control, end));
    const double remaining = double(sample_distance(n, end));
    const double root = std::sqrt((remaining * c * c + x * c_remaining * c_remaining) / d);
    return std::clamp(x / (c + root), 0.0, 1.0);
}

inline double iamf_bezier_value(double start, double control, double end, double a) noexcept {
    return (1.0 - a) * (1.0 - a) * start + 2.0 * a * (1.0 - a) * control + a * a * end;
}

// N_ctrl of a Bezier subblock (IAMF section 7.5.3): the parameter block starts
// at block_sample; the subblock begins begin_tick ticks into it and lasts
// duration ticks of rate; the control point lies round(duration * k / 256)
// ticks into it, k being control_point_relative_time in 1/256 (section 3.9.1).
// The tick becomes a sample as N_start and N_end do: floor(t * sample_rate / rate).
inline std::int64_t iamf_control_sample(std::int64_t block_sample, std::uint64_t begin_tick, std::uint64_t duration,
                                        std::uint32_t k, std::uint32_t rate, std::uint32_t sample_rate) noexcept {
    const std::uint64_t tick = begin_tick + (duration * k + 128) / 256;
    const std::uint64_t whole = tick / rate, part = (tick % rate) * sample_rate / rate;
    return block_sample + std::int64_t(whole * sample_rate + part);
}

// A direction a of the way along the shortest great circle from (az0, el0)
// to (az1, el1), in degrees, left and up positive (IAMF section 7.5.2).
inline std::array<double, 2> iamf_great_circle(double az0, double el0, double az1, double el1, double a) noexcept {
    if (a <= 0) return {az0, el0};
    if (a >= 1) return {az1, el1};
    constexpr double degrees = 180.0 / std::numbers::pi;
    const auto unit = [](double azimuth, double elevation) {
        const double t = azimuth / degrees, p = elevation / degrees;
        return std::array{std::cos(p) * std::sin(-t), std::cos(p) * std::cos(-t), std::sin(p)};
    };
    const auto p = unit(az0, el0), q = unit(az1, el1);
    const double omega = std::acos(std::clamp(p[0] * q[0] + p[1] * q[1] + p[2] * q[2], -1.0, 1.0));
    if (omega < 1e-12) return {az0, el0};
    const double wa = std::sin((1 - a) * omega) / std::sin(omega), wb = std::sin(a * omega) / std::sin(omega);
    const double x = wa * p[0] + wb * q[0], y = wa * p[1] + wb * q[1], z = wa * p[2] + wb * q[2];
    return {-std::atan2(x, y) * degrees, std::asin(std::clamp(z, -1.0, 1.0)) * degrees};
}

} // namespace ooa::detail
