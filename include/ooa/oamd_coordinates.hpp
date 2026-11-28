// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd.hpp>

namespace ooa {

// S420 §4.2.1. X increases rightwards, Y rearwards and Z upwards.
// The cuboid spans [0,1] × [0,1] × [-1,1]. A source may lie outside it.
struct OamdRoomPoint {
    double x{}, y{}, z{};
};

struct OamdInfiniteRay {
    // Intersection of the ray from the room centre with the cuboid boundary.
    OamdRoomPoint boundary;
};

struct OamdScreenAnchor {
    OamdPosition position;
    OamdScreen screen;
};

struct OamdTargetScreen {
    OamdRoomPoint bottom_left;
    double width{}, height{}; // Extents along native room X and Z.
};

enum class OamdCoordinateIssue {
    position_unavailable, screen_reference_unavailable, undefined_distance_ray,
    target_screen_required, invalid_target_screen, undefined_screen_interpolation
};

struct OamdCoordinateFailure {
    OamdCoordinateIssue issue;
    std::optional<OamdOrigin> origin; // For an unavailable decoded property.
};

using OamdAnchor = std::variant<OamdCoordinateFailure, OamdRoomPoint, OamdInfiniteRay,
                                OamdScreenAnchor, OamdBedSlot, OamdIsfSlot>;

// Accepts decoded properties; bed and ISF identities come from the programme slot.
[[nodiscard]] OamdAnchor resolve_oamd_anchor(const OamdSlot& slot,
                                             const OamdValue<OamdPosition>& position,
                                             const OamdValue<OamdScreen>& screen) noexcept;

// Optional room interpolation of a decoded SCREEN anchor (§5.2.1.3).
// The rear-wall endpoint with unit screen factor is independent of target geometry.
using OamdScreenResult = std::variant<OamdCoordinateFailure, OamdRoomPoint>;
[[nodiscard]] OamdScreenResult resolve_oamd_screen(const OamdScreenAnchor& anchor,
                                                  const std::optional<OamdTargetScreen>& target) noexcept;

} // namespace ooa
