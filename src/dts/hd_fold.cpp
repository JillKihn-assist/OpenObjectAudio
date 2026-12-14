// SPDX-License-Identifier: Apache-2.0
#include "hd_fold.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace ooa::dts {
namespace {
constexpr std::array degrees{-150., -90., -30., 0., 30., 90., 150.};
constexpr double rad = std::numbers::pi / 180;
using Ring = std::array<double, degrees.size()>;

struct Pair {
    std::size_t left, right;
    double a, b;
};

// Resolve a unit horizontal direction in the basis of adjacent speakers.
Pair horizontal(double angle) {
    if (angle < degrees.front()) angle += 360;
    const auto next = std::upper_bound(degrees.begin(), degrees.end(), angle);
    const auto left = static_cast<std::size_t>(next - degrees.begin() - 1);
    const auto right = (left + 1) % degrees.size();
    const auto end = degrees[right] + (right ? 0 : 360);
    const auto den = std::sin((end - degrees[left]) * rad);
    return {left, right, std::sin((end - angle) * rad) / den,
            std::sin((angle - degrees[left]) * rad) / den};
}

// Each virtual speaker contributes the power of three horizontal probes.
// The centre probe lands on the corresponding real speaker.
auto virtual_rows() {
    std::array<Ring, degrees.size()> rows{};
    for (std::size_t i = 0; i < rows.size(); ++i) {
        auto& row = rows[i];
        row[i] = 1;
        for (double delta : {-45., 45.}) {
            const auto [l, r, a, b] = horizontal(degrees[i] + delta);
            row[l] += 0.5 * a * a;
            row[r] += 0.5 * b * b;
        }
        const auto sum = std::accumulate(row.begin(), row.end(), 0.);
        for (auto& power : row) power /= sum;
    }
    return rows;
}

struct Point { double x, y; };

double area(Point a, Point b, Point c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

// The ray meets the planar cap above or below the real speakers. Project
// onto the unit ring and combine all enclosing triples. A point on an
// internal edge belongs to both adjacent triangles at half weight.
Ring cap(double angle, double radius) {
    constexpr double h = std::numbers::sqrt3 / 2;
    constexpr Point vertices[]{{-.5, -h}, {-1, 0}, {-.5, h}, {0, 1}, {.5, h}, {1, 0}, {.5, -h}};
    const Point p{radius * std::sin(angle), radius * std::cos(angle)};
    Ring power{};
    for (std::size_t i = 0; i < power.size(); ++i)
        for (std::size_t j = i + 1; j < power.size(); ++j)
            for (std::size_t k = j + 1; k < power.size(); ++k) {
                const auto a = vertices[i], b = vertices[j], c = vertices[k];
                const auto den = area(a, b, c);
                const double x = area(p, b, c) / den, y = area(a, p, c) / den, z = 1 - x - y;
                const auto least = std::min({x, y, z});
                constexpr double tolerance = 1e-12;
                if (least < -tolerance) continue;
                const double weight = least < tolerance ? 0.5 : 1;
                power[i] += weight * std::max(0., x);
                power[j] += weight * std::max(0., y);
                power[k] += weight * std::max(0., z);
            }
    return power;
}
} // namespace

std::array<double, 8> position_fold(double azimuth, double elevation, bool direct) noexcept {
    const auto [l, r, left, right] = horizontal(azimuth);
    const double radius = std::cos(elevation * rad);
    const double a = left * radius, b = right * radius, z = std::abs(std::sin(elevation * rad));
    Ring real{}, elevated{};
    if (z <= a + b) {
        // A side facet has two possible diagonals. Their non-negative
        // solutions are the endpoints of the interval for the left
        // virtual contribution. The mean gives equal weight to each.
        const auto t = std::midpoint(std::max(0., z - b), std::min(a, z));
        real[l] = std::max(0., a - t);
        real[r] = std::max(0., b - (z - t));
        elevated[l] = std::numbers::sqrt2 * t;
        elevated[r] = std::numbers::sqrt2 * (z - t);
    } else {
        elevated = cap(azimuth * rad, radius / z);
    }
    static const auto rows = virtual_rows();
    for (std::size_t i = 0; i < real.size(); ++i) {
        if (direct) {
            real[i] += elevated[i];
        } else {
            for (std::size_t j = 0; j < real.size(); ++j)
                real[i] += elevated[j] * rows[j][i];
        }
    }
    const auto sum = std::accumulate(real.begin(), real.end(), 0.);
    for (auto& power : real) power = std::sqrt(power / sum);
    return {real[3], real[2], real[4], 0, real[0], real[6], real[1], real[5]};
}

} // namespace ooa::dts
