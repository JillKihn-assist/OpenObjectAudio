// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cmath>
#include <iterator>
#include <numbers>

namespace ooa::detail {
namespace psr_51 {

// ETSI TS 103 584, Table 3 and §6.3.2.1. Axes are front, left, up.
// Tables 34 and 60 have identical folds, so the two hemisphere hulls
// are reflections of one another and share the same inverse matrices.
using Vector = std::array<double, 3>;
enum Vertex { L, R, C, Ls, Rs, front_l, front_r, rear_l, rear_r };
inline constexpr double h = std::numbers::sqrt2 / 2;
inline constexpr Vector speakers[]{
    {std::numbers::sqrt3 / 2, .5, 0}, {std::numbers::sqrt3 / 2, -.5, 0}, {1, 0, 0},
    {-0.3420201433256687, 0.9396926207859084, 0},   // +110 degrees
    {-0.3420201433256687, -0.9396926207859084, 0},  // -110 degrees
    {.5, .5, h}, {.5, -.5, h}, {-.5, .5, h}, {-.5, -.5, h},
};

constexpr Vector cross(Vector a, Vector b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

constexpr double dot(Vector a, Vector b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

struct Triangle {
    std::array<unsigned, 3> vertices;
    std::array<Vector, 3> inverse;
};

inline constexpr double epsilon = 1e-12;

// §6.3.5. The sum of the rows of [a b c]^-1 is the plane normal
// scaled to n.a = n.b = n.c = 1. Keep all supporting planes, including
// both triangulations of the rear and polar quadrilaterals.
inline constexpr auto hull = [] {
    struct Hull {
        std::array<Triangle, 7 + 2 * 4> triangles{};
        unsigned count{};
    } result;
    for (unsigned i = 0; i < std::size(speakers); ++i) {
        for (unsigned j = 0; j < i; ++j) {
            for (unsigned k = 0; k < j; ++k) {
                const auto a = speakers[i], b = speakers[j], c = speakers[k];
                std::array rows{cross(b, c), cross(c, a), cross(a, b)};
                const double det = dot(a, rows[0]);
                if (det >= -epsilon && det <= epsilon) continue;
                Vector normal{};
                for (auto& row : rows) {
                    for (unsigned axis = 0; axis < 3; ++axis) {
                        row[axis] /= det;
                        normal[axis] += row[axis];
                    }
                }
                bool face = true;
                for (auto p : speakers)
                    if (dot(normal, p) > 1 + epsilon) face = false;
                if (face) result.triangles[result.count++] = {{i, j, k}, rows};
            }
        }
    }
    return result;
}();
static_assert(hull.count == hull.triangles.size());

} // namespace psr_51

// Unit point source in OOA polar coordinates, output L R C LFE Ls Rs.
[[nodiscard]] inline std::array<double, 6> psr_51_gains(double azimuth_deg, double elevation_deg) noexcept {
    using namespace psr_51;
    const double a = azimuth_deg * std::numbers::pi / 180, e = elevation_deg * std::numbers::pi / 180;
    const Vector p{std::cos(e) * std::cos(a), std::cos(e) * std::sin(a), std::abs(std::sin(e))};
    std::array<double, std::size(speakers)> gains{};
    unsigned first = 0;
    for (const auto& [v, inverse] : hull.triangles) {
        const Vector g{dot(inverse[0], p), dot(inverse[1], p), dot(inverse[2], p)};
        if (g[0] < -epsilon || g[1] < -epsilon || g[2] < -epsilon) continue;

        // §6.5.3. An edge and any triangle containing it represent
        // one solution, even when their third gains straddle the tolerance.
        // Each quadrilateral gives at most two distinct solutions, one per
        // diagonal split. Their mean's divisor cancels in normalization.
        unsigned active = 0;
        for (unsigned i = 0; i < 3; ++i)
            if (g[i] > epsilon) active |= 1u << v[i];
        const unsigned shared = active & first;
        if (first && (shared == first || shared == active)) continue;
        for (unsigned i = 0; i < 3; ++i)
            if (g[i] > epsilon) gains[v[i]] += g[i];
        if (first) break;
        first = active;
    }

    // §6.5.2 and Tables 34, 60. Convert -0.4576 dB and -10 dB to
    // amplitude before adding the virtual contributions to the direct ones.
    constexpr double same = 0.948680557214704, opposite = 0.31622776601683794;
    std::array<double, 6> out{
        gains[L] + gains[front_l], gains[R] + gains[front_r], gains[C], 0,
        gains[Ls] + same * gains[rear_l] + opposite * gains[rear_r],
        gains[Rs] + same * gains[rear_r] + opposite * gains[rear_l],
    };
    double power = 0;
    for (const auto g : out) power += g * g;
    const double scale = 1 / std::sqrt(power);
    for (auto& g : out) g *= scale;
    return out;
}

} // namespace ooa::detail
