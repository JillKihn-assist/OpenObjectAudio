// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_51.hpp"

namespace ooa::detail {

enum class PsrLayout { surround_7_1, surround_5_1_4, surround_7_1_4 };

namespace psr {

// OOA's four heights are at ±30 and ±135 degrees, elevation +30.
// The upper hulls have two quadrilaterals each, rear and polar.
inline constexpr double rear = h * std::numbers::sqrt3 / 2;
inline constexpr std::array heights{
    Vector{.75, std::numbers::sqrt3 / 4, .5}, Vector{.75, -std::numbers::sqrt3 / 4, .5},
    Vector{-rear, rear, .5}, Vector{-rear, -rear, .5},
};
inline constexpr auto upper54 = make_hull<7 + 2 * 4>(hemisphere(equator5, heights));
inline constexpr auto upper74 = make_hull<9 + 2 * 4>(hemisphere(equator7, heights));

// On a pentagon or heptagon, averaging all triangles containing a ray
// changes their relative weights abruptly across a diagonal. Average the
// full triangulations instead. At a fixed edge of a convex polygon, each
// choice of third vertex leaves two independently triangulated subpolygons.
template<std::size_t N>
consteval auto cap_splits(const std::array<unsigned, N>& order) {
    constexpr unsigned catalan[]{1, 1, 2, 5, 14, 42}; // n vertices have C(n-2) triangulations.
    std::array<std::uint64_t, 1u << N> masks{};
    const auto mark = [&](auto self, unsigned a, unsigned b, unsigned index, std::uint64_t bit) -> void {
        for (unsigned i = a + 1; i < b; ++i) {
            const auto right_count = catalan[b - i - 1];
            const auto pairs = catalan[i - a - 1] * right_count;
            if (index >= pairs) {
                index -= pairs;
                continue;
            }
            masks[(1u << order[a]) | (1u << order[i]) | (1u << order[b])] |= bit;
            self(self, a, i, index / right_count, bit);
            self(self, i, b, index % right_count, bit);
            break;
        }
    };
    for (unsigned i = 0; i < catalan[N - 2]; ++i) mark(mark, 0, N - 1, i, std::uint64_t{1} << i);
    return masks;
}

// ETSI TS 103 584 §§6.3.3.2–4 on OOA geometry. Equatorial gaps are
// below 180 degrees. Each empty hemisphere receives a ring at |el|=45,
// one virtual speaker per full-range equatorial speaker. This gives one
// quadrilateral per arc plus all n-choose-3 triangles of the polar cap.
template<std::size_t N>
consteval auto virtual_hull(std::array<Vector, N> equator, std::array<unsigned, N> azimuth_order) {
    auto ring = equator;
    for (auto& p : ring) p = {h * p.x, h * p.y, h};
    auto hull = make_hull<4 * N + N * (N - 1) * (N - 2) / 6>(hemisphere(equator, ring));
    const auto splits = cap_splits(azimuth_order);
    for (auto& t : hull.triangles) {
        const auto [i, j, k] = t.vertices; // descending indices
        if (k >= N) t.cap_splits = splits[(1u << (i - N)) | (1u << (j - N)) | (1u << (k - N))];
    }
    return hull;
}

inline constexpr auto virtual5 = virtual_hull(equator5, {4, 1, 2, 0, 3});
inline constexpr auto virtual7 = virtual_hull(equator7, {6, 4, 1, 2, 0, 3, 5});

// §6.3.3.6. Project each virtual speaker to three equatorial rays at
// azimuth offsets -45, 0, +45. The centre hits the same-index speaker.
// Sum their powers, with each outer ray attenuated by 3 dB.
template<std::size_t N, std::size_t Vertices, std::size_t Faces>
auto virtual_folds(const std::array<Vector, N>& equator, const Hull<Vertices, Faces>& hull) noexcept {
    static_assert(Vertices == 2 * N);
    constexpr double side_power = 0.5011872336272722;
    std::array<std::array<double, N>, N> folds{};
    for (unsigned i = 0; i < N; ++i) {
        const auto [x, y, z] = equator[i];
        const auto a = hull.pan({h * (x + y), h * (y - x), 0});
        const auto b = hull.pan({h * (x - y), h * (y + x), 0});
        for (unsigned j = 0; j < N; ++j)
            folds[i][j] = std::sqrt((i == j) + side_power * (a[j] * a[j] + b[j] * b[j]));
    }
    return folds;
}

inline const auto folds5 = virtual_folds(equator5, virtual5);
inline const auto folds7 = virtual_folds(equator7, virtual7);

template<std::size_t N>
auto output(const std::array<double, N>& gains) noexcept {
    std::array<double, 12> out{};
    for (unsigned i = 0; i < N; ++i) out[i < 3 ? i : i + 1] = gains[i]; // Skip LFE.
    return normalized(out);
}

template<std::size_t Vertices, std::size_t N>
auto folded(const std::array<double, Vertices>& gains, const std::array<std::array<double, N>, N>& folds) noexcept {
    static_assert(Vertices == 2 * N);
    std::array<double, N> mixed{};
    for (unsigned i = 0; i < N; ++i) {
        mixed[i] = gains[i];
        for (unsigned j = 0; j < N; ++j) mixed[i] += gains[N + j] * folds[j][i];
    }
    return output(mixed);
}

} // namespace psr

// Unit point source on a nominal OOA target, in PCM plane order.
[[nodiscard]] inline std::array<double, 12> psr_gains(PsrLayout layout, psr::Vector p) noexcept {
    using namespace psr;
    const bool upper = p.z > 0;
    p.z = std::abs(p.z);
    if (layout == PsrLayout::surround_5_1_4)
        return upper ? output(upper54.pan(p)) : folded(virtual5.pan(p), folds5);
    if (layout == PsrLayout::surround_7_1_4 && upper) return output(upper74.pan(p));
    return folded(virtual7.pan(p), folds7);
}

[[nodiscard]] inline auto psr_gains(PsrLayout layout, double azimuth_deg, double elevation_deg) noexcept {
    return psr_gains(layout, psr::direction(azimuth_deg, elevation_deg));
}

} // namespace ooa::detail
