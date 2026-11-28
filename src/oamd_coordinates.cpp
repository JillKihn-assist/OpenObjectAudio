// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd_coordinates.hpp>

#include <algorithm>
#include <cmath>

namespace ooa {
namespace {

OamdAnchor room_anchor(const OamdPosition& position) noexcept {
    const auto [x, y, z] = position.coordinates;
    if (!position.distance_factor) return OamdRoomPoint{x, y, z};

    // At the cuboid boundary, one component has traversed its full half-extent.
    const double dx = x - 0.5, dy = y - 0.5;
    const double scale = std::max({2 * std::abs(dx), 2 * std::abs(dy), std::abs(z)});
    if (scale == 0)
        return OamdCoordinateFailure{OamdCoordinateIssue::undefined_distance_ray, {}};
    const OamdRoomPoint offset{dx / scale, dy / scale, z / scale};
    const double distance = *position.distance_factor;
    if (std::isinf(distance))
        return OamdInfiniteRay{{0.5 + offset.x, 0.5 + offset.y, offset.z}};
    return OamdRoomPoint{0.5 + distance * offset.x, 0.5 + distance * offset.y, distance * offset.z};
}

bool valid_target(const OamdTargetScreen& target) noexcept {
    const auto [x, y, z] = target.bottom_left;
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
           target.width > 0 && target.height > 0 &&
           std::isfinite(x + target.width) && std::isfinite(z + target.height);
}

} // namespace

OamdAnchor resolve_oamd_anchor(const OamdSlot& slot, const OamdValue<OamdPosition>& position,
                               const OamdValue<OamdScreen>& screen) noexcept {
    if (const auto* bed = std::get_if<OamdBedSlot>(&slot)) return *bed;
    if (const auto* isf = std::get_if<OamdIsfSlot>(&slot)) return *isf;
    if (!screen.value)
        return OamdCoordinateFailure{OamdCoordinateIssue::screen_reference_unavailable, screen.origin};
    if (!position.value)
        return OamdCoordinateFailure{OamdCoordinateIssue::position_unavailable, position.origin};
    if (screen.value->referenced) return OamdScreenAnchor{*position.value, *screen.value};
    return room_anchor(*position.value);
}

OamdScreenResult resolve_oamd_screen(const OamdScreenAnchor& anchor,
                                    const std::optional<OamdTargetScreen>& target) noexcept {
    const auto [x, y, z] = anchor.position.coordinates;
    // Both matrices have unit Y gain. On X and Z their product weights C_S.
    // Table 16 gives strictly positive exponents, including at the front wall.
    const double weight = anchor.screen.screen_factor * std::pow(y, anchor.screen.depth_factor);
    if (!std::isfinite(weight))
        return OamdCoordinateFailure{OamdCoordinateIssue::undefined_screen_interpolation, {}};
    if (weight == 1) return OamdRoomPoint{x, y, z};
    if (!target)
        return OamdCoordinateFailure{OamdCoordinateIssue::target_screen_required, {}};
    if (!valid_target(*target))
        return OamdCoordinateFailure{OamdCoordinateIssue::invalid_target_screen, {}};

    const double room_x = std::fma(target->width, x, target->bottom_left.x);
    const double room_z = std::fma(target->height, (z + 1) / 2, target->bottom_left.z);
    const OamdRoomPoint point{std::lerp(room_x, x, weight), y, std::lerp(room_z, z, weight)};
    if (!std::isfinite(point.x) || !std::isfinite(point.z))
        return OamdCoordinateFailure{OamdCoordinateIssue::undefined_screen_interpolation, {}};
    return point;
}

} // namespace ooa
