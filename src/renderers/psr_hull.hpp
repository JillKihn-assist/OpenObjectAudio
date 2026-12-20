// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>

namespace ooa::detail::psr {

// Axes are front, left, up. Reflect the lower hemisphere into the upper
// one before solving. The equator follows OOA channel order, omitting LFE.
struct Vector {
    double x, y, z;
};

inline constexpr double h = std::numbers::sqrt2 / 2;
inline constexpr Vector left{std::numbers::sqrt3 / 2, .5, 0}, right{left.x, -.5, 0}, centre{1, 0, 0};
inline constexpr Vector surround{-.3420201433256687, .9396926207859084, 0}; // +110 degrees
inline constexpr std::array equator5{left, right, centre, surround, Vector{surround.x, -surround.y, 0}};
inline constexpr std::array equator7{left, right, centre, Vector{0, 1, 0}, Vector{0, -1, 0},
                                    Vector{-h, h, 0}, Vector{-h, -h, 0}};

inline Vector direction(double azimuth_deg, double elevation_deg) noexcept {
    const double a = azimuth_deg * std::numbers::pi / 180, e = elevation_deg * std::numbers::pi / 180;
    return {std::cos(e) * std::cos(a), std::cos(e) * std::sin(a), std::sin(e)};
}

constexpr Vector cross(Vector a, Vector b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

constexpr double dot(Vector a, Vector b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

template<std::size_t N, std::size_t M>
constexpr auto hemisphere(const std::array<Vector, N>& equator, const std::array<Vector, M>& upper) noexcept {
    std::array<Vector, N + M> points{};
    for (unsigned i = 0; i < N; ++i) points[i] = equator[i];
    for (unsigned i = 0; i < M; ++i) points[N + i] = upper[i];
    return points;
}

struct Triangle {
    std::array<unsigned, 3> vertices;
    bool sole_triangle; // Exactly three speakers on this supporting plane.
    std::array<Vector, 3> inverse;
};

inline constexpr double epsilon = 1e-12;

template<std::size_t Vertices, std::size_t Faces>
struct Hull {
    std::array<Triangle, Faces> triangles{};

    // ETSI TS 103 584 §6.5.3. On a quadrilateral the ray can meet both
    // diagonal splits. An edge and any triangle containing it represent
    // one solution, even when their third gains straddle the tolerance.
    std::array<double, Vertices> pan(Vector p) const noexcept {
        std::array<double, Vertices> gains{};
        unsigned first = 0;
        for (const auto& [v, sole_triangle, inverse] : triangles) {
            const std::array g{dot(inverse[0], p), dot(inverse[1], p), dot(inverse[2], p)};
            if (g[0] < -epsilon || g[1] < -epsilon || g[2] < -epsilon) continue;
            if (!first && sole_triangle && g[0] > epsilon && g[1] > epsilon && g[2] > epsilon) {
                for (unsigned i = 0; i < 3; ++i) gains[v[i]] = g[i];
                return gains;
            }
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
        // The mean's divisor cancels in final normalization.
        return gains;
    }
};

// §6.3.5. The sum of the rows of [a b c]^-1 is the plane normal
// scaled to n.a = n.b = n.c = 1. Keep all triangles of a supporting
// plane, including overlapping triangles on a coplanar speaker ring.
template<std::size_t Faces, std::size_t N>
consteval auto make_hull(const std::array<Vector, N>& speakers) {
    Hull<N, Faces> result;
    unsigned count = 0;
    for (unsigned i = 0; i < N; ++i) {
        for (unsigned j = 0; j < i; ++j) {
            for (unsigned k = 0; k < j; ++k) {
                const auto a = speakers[i], b = speakers[j], c = speakers[k];
                std::array rows{cross(b, c), cross(c, a), cross(a, b)};
                const double det = dot(a, rows[0]);
                if (det >= -epsilon && det <= epsilon) continue;
                Vector normal{};
                for (auto& row : rows) {
                    normal.x += row.x /= det;
                    normal.y += row.y /= det;
                    normal.z += row.z /= det;
                }
                bool face = true;
                unsigned coplanar = 0;
                for (auto p : speakers) {
                    const double projection = dot(normal, p);
                    if (projection > 1 + epsilon) {
                        face = false;
                        break;
                    }
                    if (projection >= 1 - epsilon) ++coplanar;
                }
                if (face) result.triangles[count++] = {{i, j, k}, coplanar == 3, rows};
            }
        }
    }
    if (count != Faces) throw "unexpected PSR hull topology";
    return result;
}

// The panners only carry full-band gains. Insert the LFE slot at the
// PCM boundary, after any per-ray power calculations.
constexpr unsigned pcm_plane(unsigned i) noexcept {
    return i < 3 ? i : i + 1;
}

template<std::size_t Channels, std::size_t N>
inline auto normalized(const std::array<double, N>& gains) noexcept {
    double power = 0;
    for (const auto g : gains) power += g * g;
    const double scale = 1 / std::sqrt(power);
    std::array<double, Channels> out{};
    for (unsigned i = 0; i < N; ++i) out[pcm_plane(i)] = gains[i] * scale;
    return out;
}

} // namespace ooa::detail::psr
