// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd_coordinates.hpp>

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + " " #expr); } while (false)

constexpr double infinity = std::numeric_limits<double>::infinity();
const OamdValue<OamdScreen> room_reference{OamdOrigin::defaulted, OamdScreen{}};

OamdAnchor dynamic(OamdRoomPoint point, std::optional<double> distance = {},
                   OamdValue<OamdScreen> screen = room_reference) {
    return resolve_oamd_anchor(OamdDynamicSlot{4},
                               {OamdOrigin::signalled, OamdPosition{{point.x, point.y, point.z}, distance}},
                               screen);
}

void expect_point(const OamdRoomPoint& point, OamdRoomPoint expected) {
    CHECK(std::abs(point.x - expected.x) < 1e-13);
    CHECK(std::abs(point.y - expected.y) < 1e-13);
    CHECK(std::abs(point.z - expected.z) < 1e-13);
}

void room_positions() {
    for (const auto point : {OamdRoomPoint{.5, .5, 0}, OamdRoomPoint{0, 0, -1}, OamdRoomPoint{1, 1, 1}})
        expect_point(std::get<OamdRoomPoint>(dynamic(point)), point);

    // The ray starts at the centre. Each expected intersection is found by
    // solving for the indicated wall plane, independently of the active axis.
    struct Vector { OamdRoomPoint source, wall, at_double_distance; };
    const Vector rays[]{
        {{.625, .5, 0}, {1, .5, 0}, {1.5, .5, 0}},
        {{.375, .5, 0}, {0, .5, 0}, {-.5, .5, 0}},
        {{.5, .625, 0}, {.5, 1, 0}, {.5, 1.5, 0}},
        {{.5, .375, 0}, {.5, 0, 0}, {.5, -.5, 0}},
        {{.5, .5, .5}, {.5, .5, 1}, {.5, .5, 2}},
        {{.5, .5, -.5}, {.5, .5, -1}, {.5, .5, -2}},
        {{.75, .25, -.5}, {1, 0, -1}, {1.5, -.5, -2}},
        {{.6, .7, -.2}, {.75, 1, -.5}, {1, 1.5, -1}},
        {{.625, .375, -.75}, {2./3, 1./3, -1}, {5./6, 1./6, -2}},
    };
    for (const auto& ray : rays) {
        expect_point(std::get<OamdRoomPoint>(dynamic(ray.source, 2)), ray.at_double_distance);
        expect_point(std::get<OamdInfiniteRay>(dynamic(ray.source, infinity)).boundary, ray.wall);
    }
    for (double distance : {1.1, infinity}) {
        const auto failure = std::get<OamdCoordinateFailure>(dynamic({.5, .5, 0}, distance));
        CHECK(failure.issue == OamdCoordinateIssue::undefined_distance_ray);
        CHECK(!failure.origin);
    }
    expect_point(std::get<OamdRoomPoint>(dynamic({.5, .5, std::nextafter(0., 1.)}, 50.1)), {.5, .5, 50.1});
}

OamdScreenAnchor screen_anchor(OamdRoomPoint point, double screen_factor, double depth_factor) {
    return std::get<OamdScreenAnchor>(dynamic(point, infinity, {OamdOrigin::signalled,
                                           OamdScreen{true, screen_factor, depth_factor}}));
}

void screen_positions() {
    const OamdTargetScreen target{{.125, .2, -.75}, .5, 1};
    const auto source = screen_anchor({.75, .25, -.5}, .5, .5);
    CHECK(std::get<OamdCoordinateFailure>(resolve_oamd_screen(source, {})).issue ==
          OamdCoordinateIssue::target_screen_required);
    // C_R = (.5,.45,-.5), C_S = (.75,.25,-.5). The two X/Z gains are .25/.75;
    // C_S supplies all of Y even when the screen is away from the front wall.
    expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(source, target)), {.5625, .25, -.5});
    const OamdTargetScreen resized{{.125, .2, -.75}, 1, 2};
    expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(source, resized)), {.84375, .25, -.3125});
    CHECK((source.position.coordinates == std::array<double, 3>{.75, .25, -.5}));
    CHECK(source.position.distance_factor == infinity);
    CHECK(source.screen.referenced && source.screen.screen_factor == .5 && source.screen.depth_factor == .5);

    for (double depth : {.25, .5, 1., 2.}) {
        expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(screen_anchor({0, 0, -1}, 1, depth), target)),
                     {.125, 0, -.75});
        expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(screen_anchor({1, 0, 1}, 1, depth), target)),
                     {.625, 0, .25});
        expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(screen_anchor({.75, 1, -.5}, 1, depth), {})),
                     {.75, 1, -.5});
    }
    // Fourth root of 1/16 = 1/2, so the lowest transmitted screen factor gives weight 1/16.
    const auto shallow = screen_anchor({0, .0625, 1}, .125, .25);
    expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(shallow, target)), {.1171875, .0625, .296875});
    // At y=1/4, the largest exponent reduces the X/Z weight to 1/16.
    expect_point(std::get<OamdRoomPoint>(resolve_oamd_screen(screen_anchor({0, .25, 1}, 1, 2), target)),
                 {.1171875, .25, .296875});
    // Negative absolute Y refinement at coarse Y=0 is representable (§5.6.1.1.9).
    const auto negative_y = screen_anchor({0, -1./310, 0}, .125, .5);
    CHECK(std::get<OamdCoordinateFailure>(resolve_oamd_screen(negative_y, target)).issue ==
          OamdCoordinateIssue::undefined_screen_interpolation);
    for (const auto bad : {OamdTargetScreen{{0, 0, 0}, 0, 1}, OamdTargetScreen{{0, 0, 0}, 1, -1},
                           OamdTargetScreen{{0, infinity, 0}, 1, 1}}) {
        CHECK(std::get<OamdCoordinateFailure>(resolve_oamd_screen(source, bad)).issue ==
              OamdCoordinateIssue::invalid_target_screen);
    }
}

void decoded_rear_screen_endpoint() {
    // One dynamic slot at (46/62, 62/62, -7/15), screen factor 8/8, depth exponent 1/4.
    constexpr std::array<std::uint8_t, 10> payload{0x01, 0x04, 0x58, 0x00, 0x04,
                                                   0x6e, 0xf8, 0xe1, 0x3c, 0x00};
    const auto decoded = OamdDecoder{}.decode({payload, 0, payload.size() * 8});
    CHECK(decoded.error == OamdError::none);
    const auto& objects = std::get<OamdObjects>(decoded.frame.elements.at(0).data);
    const auto& state = objects.updates.at(0).objects.at(0);
    const auto anchor = std::get<OamdScreenAnchor>(
        resolve_oamd_anchor(decoded.frame.program.slots.at(0), state.position, state.screen));

    const std::optional<OamdTargetScreen> targets[]{
        std::nullopt, OamdTargetScreen{{.125, .2, -.75}, .5, 1}, OamdTargetScreen{{.125, .2, -.75}, 0, 1}
    };
    for (const auto& target : targets) {
        const auto result = resolve_oamd_screen(anchor, target);
        CHECK(std::holds_alternative<OamdRoomPoint>(result));
        expect_point(std::get<OamdRoomPoint>(result), {23./31, 1, -7./15});
    }
}

void slot_identity_and_provenance() {
    const OamdValue<OamdPosition> missing{OamdOrigin::unresolved_extension, {}};
    const OamdValue<OamdScreen> no_anchor{OamdOrigin::missing_predecessor, {}};
    for (unsigned instance : {0U, 1U}) {
        const OamdBedSlot bed{instance, OamdSpeaker::top_side_right};
        CHECK(std::get<OamdBedSlot>(resolve_oamd_anchor(bed, missing, no_anchor)) == bed);
    }
    const OamdIsfSlot isf{3, OamdRing::lower, 2};
    CHECK(std::get<OamdIsfSlot>(resolve_oamd_anchor(isf, missing, no_anchor)) == isf);
    const auto absent_position = std::get<OamdCoordinateFailure>(
        resolve_oamd_anchor(OamdDynamicSlot{}, missing, room_reference));
    CHECK(absent_position.issue == OamdCoordinateIssue::position_unavailable);
    CHECK(absent_position.origin == OamdOrigin::unresolved_extension);
    const auto absent_screen = std::get<OamdCoordinateFailure>(dynamic({.5, .25, 0}, {}, no_anchor));
    CHECK(absent_screen.issue == OamdCoordinateIssue::screen_reference_unavailable);
    CHECK(absent_screen.origin == OamdOrigin::missing_predecessor);
}
} // namespace

int main() {
    try {
        room_positions();
        screen_positions();
        decoded_rear_screen_endpoint();
        slot_identity_and_provenance();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
