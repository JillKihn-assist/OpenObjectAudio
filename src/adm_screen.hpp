// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"

#include <array>
#include <cmath>
#include <numbers>
#include <optional>
#include <type_traits>
#include <variant>

namespace ooa::detail {

// ADM coordinates: x right, y front, z up; azimuth left and elevation up
// positive, in degrees.
inline std::array<double, 3> adm_vector(double azimuth, double elevation, double distance) noexcept {
    const double a = azimuth * std::numbers::pi / 180.0, e = elevation * std::numbers::pi / 180.0;
    return {-std::sin(a) * std::cos(e) * distance, std::cos(a) * std::cos(e) * distance,
            std::sin(e) * distance};
}
inline double adm_azimuth(const std::array<double, 3>& v) noexcept {
    return std::atan2(-v[0], v[1]) * 180.0 / std::numbers::pi;
}
inline double adm_elevation(const std::array<double, 3>& v) noexcept {
    return std::atan2(v[2], std::hypot(v[0], v[1])) * 180.0 / std::numbers::pi;
}

// The azimuths of the left and right edges and the elevations of the bottom
// and top edges of a screen (BS.2127 screen handling).
struct AdmScreenEdges {
    double left_azimuth, right_azimuth, bottom_elevation, top_elevation;
};

// The screen surface is centre + x * x_vec + z * z_vec for x and z in [-1, 1],
// x_vec pointing right and z_vec up. A polar screen's axes follow its centre
// direction; a Cartesian screen's are the room axes. The edges are undefined
// when the screen reaches behind the listener or over a pole.
inline std::optional<AdmScreenEdges> adm_screen_edges(const AdmScreen& screen) noexcept {
    std::array<double, 3> centre, x_vec, z_vec;
    if (const auto* s = std::get_if<AdmPolarScreen>(&screen)) {
        const double width = s->distance * std::tan(s->width_azimuth * std::numbers::pi / 360.0);
        const double height = width / s->aspect_ratio;
        centre = adm_vector(s->azimuth, s->elevation, s->distance);
        x_vec = adm_vector(s->azimuth - 90.0, 0.0, width);
        z_vec = adm_vector(s->azimuth, s->elevation + 90.0, height);
    } else {
        const auto& c = std::get<AdmCartesianScreen>(screen);
        const double width = c.width_x / 2.0, height = width / c.aspect_ratio;
        centre = {c.x, c.y, c.z};
        x_vec = {width, 0.0, 0.0};
        z_vec = {0.0, 0.0, height};
    }
    const auto minus = [&](const std::array<double, 3>& v) {
        return std::array{centre[0] - v[0], centre[1] - v[1], centre[2] - v[2]};
    };
    const auto plus = [&](const std::array<double, 3>& v) {
        return std::array{centre[0] + v[0], centre[1] + v[1], centre[2] + v[2]};
    };
    const AdmScreenEdges edges{adm_azimuth(minus(x_vec)), adm_azimuth(plus(x_vec)), adm_elevation(minus(z_vec)),
                               adm_elevation(plus(z_vec))};
    // Crossing either pole reverses the horizontal direction of one vertical edge.
    const double vertical_azimuth_span = std::abs(adm_azimuth(minus(z_vec)) - adm_azimuth(plus(z_vec)));
    if (!(edges.right_azimuth <= edges.left_azimuth) || !(vertical_azimuth_span <= 1e-3) ||
        !std::isfinite(edges.bottom_elevation) || !std::isfinite(edges.top_elevation))
        return std::nullopt;
    return edges;
}

// Ranges of BS.2076 tables A1-44 and A1-45, with edges that BS.2127 can use:
// a polar screen at a positive distance, and no screen reaching behind the
// listener or over a pole.
inline bool adm_screen_valid(const AdmScreen& screen) noexcept {
    const bool ranges = std::visit([](const auto& s) {
        if (!std::isfinite(s.aspect_ratio) || !(s.aspect_ratio > 0.0)) return false;
        if constexpr (std::is_same_v<std::decay_t<decltype(s)>, AdmPolarScreen>)
            return std::isfinite(s.azimuth) && std::isfinite(s.elevation) && s.distance > 0.0 &&
                   s.distance <= 1.0 && s.width_azimuth > 0.0 && s.width_azimuth <= 180.0;
        else
            return std::abs(s.x) <= 1.0 && std::abs(s.y) <= 1.0 && std::abs(s.z) <= 1.0 && s.width_x > 0.0 &&
                   s.width_x <= 2.0;
    }, screen);
    return ranges && adm_screen_edges(screen).has_value();
}

// Piecewise linear interpolation through four increasing points, holding the
// end values outside them.
inline double adm_interpolate(double x, const std::array<double, 4>& xp, const std::array<double, 4>& fp) noexcept {
    if (x <= xp[0]) return fp[0];
    for (std::size_t i = 0; i + 1 < xp.size(); ++i)
        if (x <= xp[i + 1])
            return xp[i + 1] == xp[i] ? fp[i + 1] : fp[i] + (fp[i + 1] - fp[i]) * (x - xp[i]) / (xp[i + 1] - xp[i]);
    return fp[3];
}

} // namespace ooa::detail
