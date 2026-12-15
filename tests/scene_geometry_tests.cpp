// SPDX-License-Identifier: Apache-2.0
#include "ooa/scene.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
std::size_t checks = 0;

void require(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}

void near(double actual, double expected, const char* message) {
    require(std::abs(actual - expected) <= 1e-11 * std::max(1.0, std::abs(expected)), message);
}

void geometry() {
    using namespace ooa;
    const auto left = to_cartesian({90.0, 0.0, 2.0});
    near(left->x, -2.0, "positive azimuth is left");
    near(left->y, 0.0, "left is perpendicular to front");
    const auto front = to_cartesian({0.0, 0.0, 2.0});
    near(front->y, 2.0, "front is positive y");
    const auto up = to_cartesian({0.0, 90.0, 2.0});
    near(up->z, 2.0, "elevation points up");
    const auto diagonal = to_cartesian({45.0, 0.0, 1.0});
    near(diagonal->x, -std::sqrt(0.5), "Euclidean diagonal x");
    near(diagonal->y, std::sqrt(0.5), "Euclidean diagonal y");
    for (double az : {-180.0, -135.0, -90.0, -30.0, 0.0, 30.0, 90.0, 135.0, 180.0}) {
        for (double el : {-90.0, -30.0, 0.0, 30.0, 90.0}) {
            for (double radius : {0.01, 1.0, 12.0}) {
                const auto p = *to_cartesian({az, el, radius});
                const auto polar = to_polar(p);
                require(polar.has_value(), "finite Cartesian position converts");
                const auto roundtrip = *to_cartesian(*polar);
                near(roundtrip.x, p.x, "round trip x");
                near(roundtrip.y, p.y, "round trip y");
                near(roundtrip.z, p.z, "round trip z");
                near(polar->distance, radius, "round trip radius");
            }
        }
    }
    require(!to_cartesian({181.0, 0.0, 1.0}), "out of range azimuth rejected");
    require(!to_cartesian({0.0, -91.0, 1.0}), "out of range elevation rejected");
    require(!to_cartesian({0.0, 0.0, -1.0}), "negative radius rejected");
    require(!to_polar({std::numeric_limits<double>::infinity(), 0.0, 0.0}), "infinite coordinate rejected");
    const double max = std::numeric_limits<double>::max();
    require(!to_polar({max, max, max}), "unrepresentable radius rejected");
    const auto origin = *to_polar({0.0, 0.0, 0.0});
    near(origin.distance, 0.0, "origin distance");
    near(origin.azimuth, 0.0, "origin canonical azimuth");
    near(to_polar({0.0, 0.0, -1.0})->elevation, -90.0, "south pole elevation");
}

void layouts_and_mapping() {
    using namespace ooa;
    const std::array presets{LayoutPreset::stereo, LayoutPreset::surround_5_1,
                            LayoutPreset::itu_2_5_0, LayoutPreset::surround_5_1_2_top_side,
                            LayoutPreset::surround_7_1_2_top_side};
    const std::array<std::size_t, 5> channels{2, 6, 8, 8, 10};
    for (std::size_t k = 0; k < presets.size(); ++k) {
        const auto source = make_layout(presets[k]);
        require(source.size() == channels[k], "preset channel count");
        require(static_cast<bool>(validate_layout(source)), "preset validates");
        auto target = source;
        std::reverse(target.begin(), target.end());
        const auto mapping = make_channel_permutation(source, target);
        require(static_cast<bool>(mapping), "reordered layout maps");
        // A separate impulse in every source channel proves semantic reorder.
        for (std::size_t impulse = 0; impulse < source.size(); ++impulse) {
            std::vector<double> input(source.size(), 0.0);
            input[impulse] = 1.0;
            for (std::size_t out = 0; out < target.size(); ++out) {
                const double actual = input[mapping.source_for_target[out]];
                const double expected = source[impulse].role == target[out].role ? 1.0 : 0.0;
                near(actual, expected, "impulse reaches its speaker identity");
            }
        }
    }
    auto surround = make_layout(LayoutPreset::surround_5_1);
    require(surround[4].role == SpeakerRole::surround_left, "5.1 surround role");
    near(surround[4].position->azimuth, 110.0, "5.1 surround nominal angle");
    const auto top_front = make_layout(LayoutPreset::itu_2_5_0);
    auto top_side = make_layout(LayoutPreset::surround_5_1_2_top_side);
    near(top_front[6].position->azimuth, 30.0, "ITU C top front nominal angle");
    near(top_side[6].position->azimuth, 90.0, "OOA top side nominal angle");
    require(make_channel_permutation(top_front, top_side).error == MappingError::missing_identity,
            "equal channel count cannot route top front to top side");
    auto top_middle = top_side;
    top_middle[6].role = SpeakerRole::top_middle_left;
    top_middle[7].role = SpeakerRole::top_middle_right;
    require(make_channel_permutation(top_side, top_middle).error == MappingError::missing_identity,
            "top middle requires explicit host semantics even with identical geometry");
    auto changed = top_side;
    changed[6].position->azimuth = 45.0;
    require(make_channel_permutation(top_side, changed).error == MappingError::geometry_mismatch,
            "same role with changed geometry requires rendering");
    require(make_channel_permutation(surround, top_side).error == MappingError::channel_count_mismatch,
            "channel reorder cannot upmix");
    auto wrong = surround;
    wrong[1] = wrong[0];
    require(validate_layout(wrong).error == LayoutError::duplicate_identity, "duplicate speaker rejected");
    wrong = surround;
    wrong[0].position.reset();
    require(validate_layout(wrong).error == LayoutError::missing_position, "directional speaker needs position");
    require(static_cast<bool>(validate_layout(wrong, LayoutPurpose::source_description)),
            "named source channel conveys identity with an unknown position");
    require(!surround[3].position, "LFE has no invented directional position");
    auto measured = surround;
    measured[3].position = PolarPosition{70.0, -20.0, 2.5};
    require(static_cast<bool>(make_channel_permutation(surround, measured)),
            "LFE routing depends on identity rather than physical placement");
    wrong = surround;
    wrong[0].position->distance = 0.0;
    require(validate_layout(wrong).error == LayoutError::invalid_position, "speaker at listener rejected");
    require(validate_layout(wrong, LayoutPurpose::source_description).error == LayoutError::invalid_position,
            "supplied source geometry must have positive distance");
    SpeakerLayout custom{{SpeakerRole::custom, PolarPosition{180.0, 10.0, 2.0}, 41},
                         {SpeakerRole::custom, PolarPosition{40.0, 70.0, 3.0}, 42}};
    require(static_cast<bool>(validate_layout(custom)), "custom geometry accepted");
    auto unknown_geometry = custom;
    unknown_geometry[1].position.reset();
    require(validate_layout(unknown_geometry, LayoutPurpose::source_description).error == LayoutError::missing_position,
            "custom source channels carry explicit geometry");
    auto equivalent = custom;
    equivalent[0].position->azimuth = -180.0;
    require(static_cast<bool>(make_channel_permutation(custom, equivalent)), "wrapped physical direction matches");
    equivalent[0].custom_id = 99;
    require(make_channel_permutation(custom, equivalent).error == MappingError::missing_identity,
            "custom positions require matching identity");
    equivalent[0].custom_id = 42;
    require(validate_layout(equivalent).error == LayoutError::duplicate_identity, "duplicate custom id rejected");
    custom[0].custom_id = 0;
    require(validate_layout(custom).error == LayoutError::invalid_identity, "custom id zero rejected");
}

void extended_source_roles() {
    using namespace ooa;
    using enum SpeakerRole;
    const std::array directional{back_centre, front_left_of_centre, front_right_of_centre,
                                 surround_direct_left, surround_direct_right, wide_left, wide_right,
                                 top_front_centre, top_surround_left, top_surround_right, top_rear_centre,
                                 bottom_front_centre, bottom_front_left, bottom_front_right,
                                 top_side_left, top_side_right, top_rear_left, top_rear_right};
    SpeakerLayout channels{{lfe, {}, 0}, {lfe2, {}, 0}};
    require(static_cast<bool>(validate_layout(channels)), "LFE and LFE2 accept independent outputs");
    for (auto role : directional) {
        channels.push_back({role, {}, 0});
        const auto target_check = validate_layout(channels);
        require(target_check.error == LayoutError::missing_position &&
                target_check.speaker_index == channels.size() - 1,
                "each directional output requires geometry");
        require(static_cast<bool>(validate_layout(channels, LayoutPurpose::source_description)),
                "named source conveys identity alone");
        // Equal synthetic directions isolate the role from the geometry in the permutation.
        channels.back().position = PolarPosition{0, 0, 1};
    }
    auto target = channels;
    std::reverse(target.begin(), target.end());
    target[target.size() - 2].position = PolarPosition{60, 0, 2};
    auto reordered = make_channel_permutation(channels, target);
    require(static_cast<bool>(reordered), "extended roles admit exact reorder");
    for (std::size_t i = 0; i < target.size(); ++i) {
        require(reordered.source_for_target[i] == channels.size() - i - 1,
                "each source reaches its distinct destination, including two LFE outputs");
    }
    for (int unknown : {-1, static_cast<int>(bottom_front_right) + 1}) {
        SpeakerLayout invalid{{static_cast<SpeakerRole>(unknown), {}, 0}};
        require(validate_layout(invalid, LayoutPurpose::source_description).error ==
                LayoutError::invalid_identity, "source rejects out-of-range role");
    }
}

void scene_time() {
    using namespace ooa;
    ObjectScene scene{48000, {{7, 0, {{-4, 4, {{-1.0, 1.0, 0.0}, 0.0}, {{1.0, 1.0, 2.0}, 1.0}},
                                    {4, 8, {{10.0, 0.0, 0.0}, 0.5}, {{10.0, 0.0, 0.0}, 0.5}},
                                    {12, 16, {{0.0, 0.0, 1.0}, 1.0}, {{0.0, 0.0, 1.0}, 1.0}}}}}};
    require(static_cast<bool>(validate_scene(scene, 1)), "sample-timed scene validates");
    const auto& track = scene.objects[0];
    require(!sample_object(track, -5), "before first segment inactive");
    near(sample_object(track, -4)->position.x, -1.0, "segment start inclusive");
    const auto middle = *sample_object(track, 0);
    near(middle.position.x, 0.0, "linear moving x midpoint");
    near(middle.position.z, 1.0, "linear moving height midpoint");
    near(middle.gain, 0.5, "linear amplitude midpoint");
    near(sample_object(track, 3)->position.x, 0.75, "last in-range sample has fraction 7/8");
    near(sample_object(track, 4)->position.x, 10.0, "next segment owns shared boundary");
    require(!sample_object(track, 8), "segment end exclusive");
    require(!sample_object(track, 10), "metadata gap inactive");
    require(!sample_object(track, 16), "final end exclusive");
    // A duration of 8 remains exact even beyond double's exact integer range.
    constexpr std::int64_t far = (std::int64_t{1} << 60);
    scene.objects[0].segments = {{far, far + 8, {{0.0, 0.0, 0.0}, 0.0}, {{8.0, 0.0, 0.0}, 1.0}}};
    require(static_cast<bool>(validate_scene(scene, 1)), "large timestamps validate");
    near(sample_object(scene.objects[0], far + 1)->position.x, 1.0, "large epoch retains one-frame resolution");
    scene.objects[0].segments[0].begin_frame = std::numeric_limits<std::int64_t>::min();
    scene.objects[0].segments[0].end_frame = std::numeric_limits<std::int64_t>::max();
    near(sample_object(scene.objects[0], 0)->gain, 0.5, "full signed timestamp range avoids overflow");
    auto invalid = scene;
    invalid.sample_rate = 0;
    require(validate_scene(invalid, 1).error == SceneError::invalid_sample_rate, "zero sample rate rejected");
    invalid = scene;
    invalid.objects[0].pcm_channel = 1;
    require(validate_scene(invalid, 1).error == SceneError::invalid_pcm_channel, "unbound PCM channel rejected");
    invalid = scene;
    invalid.objects.push_back(scene.objects[0]);
    invalid.objects[1].pcm_channel = 1;
    require(validate_scene(invalid, 2).error == SceneError::duplicate_object_id, "duplicate object id rejected");
    invalid.objects[1].id = 8;
    invalid.objects[1].pcm_channel = 0;
    require(validate_scene(invalid, 2).error == SceneError::duplicate_pcm_channel, "ambiguous PCM binding rejected");
    invalid = scene;
    invalid.objects[0].segments[0].end_frame = invalid.objects[0].segments[0].begin_frame;
    require(validate_scene(invalid, 1).error == SceneError::invalid_interval, "empty interval rejected");
    invalid = scene;
    invalid.objects[0].segments.push_back(scene.objects[0].segments[0]);
    require(validate_scene(invalid, 1).error == SceneError::overlapping_segments, "overlap rejected");
    invalid = scene;
    invalid.objects[0].segments[0].last.gain = -0.1;
    require(validate_scene(invalid, 1).error == SceneError::invalid_state, "negative amplitude rejected");
    invalid.objects[0].segments[0].last.gain = 1.0;
    invalid.objects[0].segments[0].last.position.z = std::numeric_limits<double>::quiet_NaN();
    require(validate_scene(invalid, 1).error == SceneError::invalid_state, "nonfinite object position rejected");
    ObjectTrack crossing{1,0,{{0,48000,{{0,1,0},1},{{0,-2,0},1}}}};
    require(sample_object(crossing,16000)->position.y == 0, "track crosses origin at the exact sample");
    constexpr std::int64_t long_span = std::int64_t{1} << 54;
    crossing.segments = {{0,long_span,{{0,1,0},1},{{},0}}};
    require(sample_object(crossing,long_span-1)->position.y == std::ldexp(1.,-54),
            "track preserves last positive sample before origin");
    require(!sample_object(ObjectTrack{}, 0), "empty track inactive");
    require(static_cast<bool>(validate_scene({48000, {}}, 0)), "empty scene has no PCM requirement");
}
} // namespace

int main() {
    try {
        geometry();
        layouts_and_mapping();
        extended_source_roles();
        scene_time();
        std::cout << "scene geometry: " << checks << " behavior checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "scene geometry check " << checks << " failed: " << error.what() << '\n';
        return 1;
    }
}
