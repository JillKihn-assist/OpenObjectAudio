// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"
#include "psr.hpp"

#include <algorithm>
#include <optional>

namespace ooa::detail {
namespace psr {

// OOA quadrature for the angular metadata in TS 103 491 §7.8.11.28.
// TS 103 584 §5.2.1 specifies the point panner on the unit sphere.
inline constexpr unsigned cell_degrees = 15;
inline constexpr unsigned ring_degrees = 60;

template<class Visit>
inline void spread_axis(double centre_deg, double width, bool reflect_full, Visit sample) noexcept {
    const double half = .5 * width;
    if (half == 0) {
        sample(centre_deg, 1., false);
        return;
    }
    // Grow the interval outwards. Each new edge cell starts with zero
    // weight, leaving all completed 15° cells in place.
    const auto span = [&](double centre, double radius, double weight, bool reflect) {
        for (double start = 0; start < radius; start += cell_degrees) {
            const double length = std::min<double>(cell_degrees, radius - start);
            const double offset = start + .5 * length;
            const double share = weight * length / (2 * radius);
            if (!reflect) sample(centre - offset, share, false);
            sample(centre + offset, share, reflect);
        }
    };
    // Fade to a fixed grid over the last pair of cells of a full turn.
    const double full = std::max(0., (width - 330) / 30);
    if (full < 1) span(centre_deg, half, 1 - full, false);
    if (full > 0) span(0, 180, full, reflect_full);
}

inline const auto bearings = [] {
    std::array<std::array<double, 2>, 12> points{};
    for (unsigned j = 0; j < points.size(); ++j) {
        const double theta = (j + .5) * std::numbers::pi / 6;
        points[j] = {std::cos(theta), std::sin(theta)};
    }
    return points;
}();

template<class Visit>
inline void cap_samples(double az, double el, double aperture, double weight, Visit visit) noexcept {
    const Vector p = direction(az, el);
    const double angle = az * std::numbers::pi / 180;
    const double c = std::cos(angle), s = std::sin(angle);
    const Vector east{-s, c, 0};
    const Vector north = cross(p, east);
    const double sine = std::sin(aperture * std::numbers::pi / 720);
    const double depth = 2 * sine * sine;
    const auto grid = [&](Vector u, double fraction) {
        if (fraction == 0) return;
        const Vector v = cross(p, u);
        // Ring width in normalized cap area is proportional to the
        // aperture interval. A partial final ring uses its own midpoint.
        for (double start = 0; start < aperture; start += ring_degrees) {
            const double length = std::min<double>(ring_degrees, aperture - start);
            const double share = weight * fraction * (length / aperture) / 12;
            // Preserve the transverse radius even if z rounds to unity.
            const double drop = depth * ((start + .5 * length) / aperture);
            const double z = 1 - drop;
            const double radius = std::sqrt(drop * (2 - drop));
            for (const auto& bearing : bearings) {
                const double x = radius * bearing[0], y = radius * bearing[1];
                visit(Vector{z * p.x + x * u.x + y * v.x, z * p.y + x * u.y + y * v.y,
                             z * p.z + x * u.z + y * v.z}, share);
            }
        }
    };
    // The local grid turns with longitude at the poles. Rotate a second
    // grid by -sign(el)*az so that it approaches a fixed orientation there.
    // Its weight vanishes at the equator, where the rotation changes sign.
    const double polar = p.z * p.z;
    grid(east, 1 - polar);
    const double turn = el < 0 ? s : -s;
    grid({c * east.x + turn * north.x, c * east.y + turn * north.y, turn * north.z}, polar);
}

struct Accumulator {
    std::array<double, 12> power{};
    double total{};

    // A single upper triangle has three direct contributions. make_hull
    // lists vertices in descending order, so sum their squares in reverse
    // to preserve the channel order of the full normalization loop.
    OOA_PSR_INLINE bool add_single(const auto& hull, Vector p, double weight, RayHint* hint) noexcept {
        if (!hint || hint->first >= hull.triangles.size()) return false;
        const auto& triangle = hull.triangles[hint->first];
        if (!triangle.sole_triangle) return false;
        const auto g = triangle.solve(p);
        if (!inside(g)) {
            // Resume the ordered search without retrying this face.
            hint->first = static_cast<std::uint8_t>(hull.triangles.size());
            return false;
        }
        const std::array square{g[0] * g[0], g[1] * g[1], g[2] * g[2]};
        const double scale = weight / (square[2] + square[1] + square[0]);
        for (unsigned i = 0; i < 3; ++i) power[pcm_plane(triangle.vertices[i])] += scale * square[i];
        total += weight;
        return true;
    }

    // Integrate squared amplitudes directly. Unit-power normalization
    // becomes a single scale factor per ray.
    OOA_PSR_INLINE void add(std::optional<PsrLayout> layout, Vector p, double weight, RayHint* hint = nullptr) noexcept {
        const auto accumulate = [&](auto gains) {
            double norm = 0;
            for (auto& g : gains) {
                g *= g;
                norm += g;
            }
            const double scale = weight / norm;
            for (unsigned i = 0; i < gains.size(); ++i) power[pcm_plane(i)] += scale * gains[i];
        };
        if (sparse_triangles && layout && p.z > 0) {
            if (*layout == PsrLayout::surround_7_1_4 && add_single(upper74, p, weight, hint)) return;
            if (*layout == PsrLayout::surround_5_1_4 && add_single(upper54, p, weight, hint)) return;
        }
        if (layout) pan(*layout, p, accumulate, hint);
        else accumulate(psr_51_raw(p, hint));
        total += weight;
    }
};

struct ExtentScratch {
    // Above 330° the fixed longitude contribution depends on latitude and
    // spread, but not on the moving centre's longitude. Keep the weighted
    // half-grid intact so the summation order is unchanged on a cache hit.
    struct Key {
        std::optional<PsrLayout> layout;
        double elevation, width, height;
        bool arc_cap;
        bool operator==(const Key&) const = default;
    };
    Key key{};
    Accumulator half;

    // One moving turn and half a reflected turn. At each longitude use
    // either two cap grids or two full latitude sweeps.
    static constexpr auto longitudes = (360 + 180) / cell_degrees;
    static constexpr auto cap = 2 * (360 / ring_degrees) * bearings.size();
    static constexpr auto rectangle = 2 * (360 / cell_degrees);

    // Two sets of face indices let interleaved trajectories resume their
    // previous grids. Each hit still validates the current ray.
    struct History {
        Vector centre{};
        std::array<RayHint, longitudes * std::max<std::size_t>(cap, rectangle)> hints{};
    };
    std::array<History, 2> histories{};
};

inline auto angular_power(std::optional<PsrLayout> layout, double az, double el, bool arc_cap,
                          PointSpread spread, ExtentScratch* scratch) noexcept {
    Accumulator sum, half;
    const auto aperture = arc_cap ? spread.second : 0.;
    // A latitude arc collapses at either pole. A complete sphere has no
    // preferred axis, so blend in one north-pole grid over the last ring.
    const double full = std::max(0., (aperture - 300) / 60);
    if (aperture > 0 && std::abs(el) == 90) {
        az = 0;
        spread.first = 0;
    }
    if (full < 1) {
        const ExtentScratch::Key key{layout, el, spread.first, spread.second, arc_cap};
        const bool reuse = scratch && spread.first > 330 && scratch->key == key;
        RayHint* hint = nullptr;
        if (scratch) {
            const auto centre = direction(az, el);
            // Unit vectors maximize their dot product at the nearest
            // direction. An unused history has zero score.
            auto& [a, b] = scratch->histories;
            auto& closest = dot(centre, a.centre) >= dot(centre, b.centre) ? a : b;
            hint = closest.hints.data();
            closest.centre = centre;
        }
        // A rectangle shares latitude rows across all longitudes. The
        // moving and fixed grids each span at most one complete turn.
        struct Latitude { double sine, cosine, weight; };
        std::array<Latitude, ExtentScratch::rectangle> latitudes;
        unsigned count = 0;
        if (aperture == 0) {
            spread_axis(el, spread.second, false, [&](double e, double weight, bool) {
                const double angle = e * std::numbers::pi / 180;
                latitudes[count++] = {std::sin(angle), std::cos(angle), weight};
            });
        }
        // On the fixed longitude grid, reflected arcs have the same
        // weights and exchange each left/right pair. Reflection maps the
        // ring bearings onto themselves, including after the polar turn.
        spread_axis(az, spread.first, true, [&](double a, double weight, bool reflect) {
            if (reflect && reuse) return;
            auto& dest = reflect ? half : sum;
            const auto add = [&](Vector p, double w) { dest.add(layout, p, w, hint ? hint++ : nullptr); };
            if (aperture > 0) {
                cap_samples(a, el, aperture, (1 - full) * weight, add);
            } else {
                // Extending the meridian through a pole rotates the azimuth by 180°.
                const double angle = a * std::numbers::pi / 180;
                const double c = std::cos(angle), s = std::sin(angle);
                for (unsigned i = 0; i < count; ++i) {
                    const auto [z, radius, share] = latitudes[i];
                    add({radius * c, radius * s, z}, weight * share);
                }
            }
        });
        if (reuse) half = scratch->half;
        else if (scratch && half.total > 0) {
            scratch->key = key;
            scratch->half = half;
        }
    }
    if (full > 0)
        cap_samples(0, 90, 360, full, [&](Vector p, double w) { sum.add(layout, p, w); });
    if (half.total > 0) {
        for (unsigned i = 0; i < sum.power.size(); ++i) {
            const unsigned partner = i == 2 || i == 3 ? i : (i ^ 1); // Keep centre and LFE.
            sum.power[i] += half.power[i] + half.power[partner];
        }
        sum.total += 2 * half.total;
    }
    return sum;
}

} // namespace psr

struct PsrExtentPower {
    std::array<double, 12> power{}; // PCM plane order, including a silent LFE.
    double scale_radius{};         // Divide source amplitude by this distance.
};

// OOA near-field model: interpolate in power between equal full-band
// contributions at the listener and the directional distribution at r=1.
// Both radial endpoints use the same angular distribution. Factor out
// the nearer attenuation to preserve a finite gain/radius for large radii.
[[nodiscard]] inline PsrExtentPower psr_extent_power(std::optional<PsrLayout> layout, double az, double el,
                                                     bool arc_cap, PointSpread spread, PointRadius radial,
                                                     psr::ExtentScratch* scratch = nullptr) noexcept {
    PsrExtentPower out;
    out.scale_radius = std::max(1., std::min(radial.radius, radial.radius_aux));
    double directional = 0, uniform = 0;
    const auto endpoint = [&](double r, double weight) {
        const double gain = out.scale_radius / std::max(1., r);
        const double fraction = std::min(1., r);
        directional += weight * gain * gain * fraction;
        uniform += weight * gain * gain * (1 - fraction);
    };
    const bool interval = radial.radius != radial.radius_aux;
    endpoint(radial.radius, interval ? .5 : 1.);
    if (interval) endpoint(radial.radius_aux, .5);

    if (directional > 0) {
        if (spread.first == 0 && spread.second == 0) {
            const auto point = [&](const auto& gains) {
                for (unsigned i = 0; i < gains.size(); ++i) out.power[i] = gains[i] * gains[i] * directional;
            };
            if (layout) point(psr_gains(*layout, az, el));
            else point(psr_51_gains(az, el));
        } else {
            const auto sum = psr::angular_power(layout, az, el, arc_cap, spread, scratch);
            const double scale = directional / sum.total;
            for (unsigned i = 0; i < sum.power.size(); ++i) out.power[i] = sum.power[i] * scale;
        }
    }
    if (uniform > 0) {
        using enum PsrLayout;
        const unsigned channels = !layout ? 6 : *layout == surround_7_1 ? 8 : *layout == surround_5_1_4 ? 10 : 12;
        for (unsigned i = 0; i < channels; ++i)
            if (i != 3) out.power[i] += uniform / (channels - 1);
    }
    return out;
}

} // namespace ooa::detail
