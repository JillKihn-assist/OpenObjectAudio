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
template<class Visit>
inline void spread_axis(double centre_deg, double width, Visit sample) noexcept {
    const double half = .5 * width;
    if (half == 0) {
        sample(centre_deg, 1.);
        return;
    }
    // Grow the interval outwards. Each new edge cell starts with zero
    // weight, leaving all completed 15° cells in place.
    const auto span = [&](double centre, double radius, double weight) {
        for (double start = 0; start < radius; start += 15) {
            const double length = std::min(15., radius - start);
            const double offset = start + .5 * length;
            const double share = weight * length / (2 * radius);
            sample(centre - offset, share);
            sample(centre + offset, share);
        }
    };
    // Fade to a fixed grid over the last pair of cells of a full turn.
    const double full = std::max(0., (width - 330) / 30);
    if (full < 1) span(centre_deg, half, 1 - full);
    if (full > 0) span(0, 180, full);
}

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
        for (double start = 0; start < aperture; start += 60) {
            const double length = std::min(60., aperture - start);
            const double share = weight * fraction * (length / aperture) / 12;
            // Preserve the transverse radius even if z rounds to unity.
            const double drop = depth * ((start + .5 * length) / aperture);
            const double z = 1 - drop;
            const double radius = std::sqrt(drop * (2 - drop));
            for (int j = 0; j < 12; ++j) {
                const double theta = (j + .5) * std::numbers::pi / 6;
                const double x = radius * std::cos(theta), y = radius * std::sin(theta);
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

template<class Visit>
inline void angular_samples(double az, double el, bool arc_cap, PointSpread spread, Visit visit) noexcept {
    if (!arc_cap || spread.second == 0) {
        // Extending the meridian through a pole rotates the azimuth by 180°.
        spread_axis(az, spread.first, [&](double a, double wa) {
            spread_axis(el, spread.second, [&](double e, double we) { visit(direction(a, e), wa * we); });
        });
        return;
    }

    // A latitude arc collapses at either pole. A complete sphere has no
    // preferred axis, so blend in one north-pole grid over the last ring.
    const auto aperture = spread.second;
    const double full = std::max(0., (aperture - 300) / 60);
    if (full < 1) {
        if (std::abs(el) == 90) {
            az = 0;
            spread.first = 0;
        }
        spread_axis(az, spread.first, [&](double a, double weight) {
            cap_samples(a, el, aperture, (1 - full) * weight, visit);
        });
    }
    if (full > 0) cap_samples(0, 90, 360, full, visit);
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
                                                     bool arc_cap, PointSpread spread, PointRadius radial) noexcept {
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
        double sum = 0;
        psr::angular_samples(az, el, arc_cap, spread, [&](psr::Vector p, double weight) {
            const auto add = [&](const auto& gains) {
                for (unsigned i = 0; i < gains.size(); ++i) out.power[i] += weight * gains[i] * gains[i];
            };
            if (layout) add(psr_gains(*layout, p));
            else add(psr_51_gains(p));
            sum += weight;
        });
        for (auto& value : out.power) value *= directional / sum;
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
