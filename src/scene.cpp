// SPDX-License-Identifier: Apache-2.0
#include "ooa/scene.hpp"

#include <algorithm>
#include <cmath>

namespace ooa {
namespace {
bool valid_state(const ObjectState& state) noexcept {
    return is_valid(state.position) && std::isfinite(state.gain) && state.gain >= 0.0;
}

// Unsigned subtraction gives the exact nonnegative distance between ordered
// int64 timestamps, including intervals spanning zero and larger than INT64_MAX.
std::uint64_t frame_distance(std::int64_t later, std::int64_t earlier) noexcept {
    return static_cast<std::uint64_t>(later) - static_cast<std::uint64_t>(earlier);
}
} // namespace

SceneValidation validate_scene(const ObjectScene& scene, std::size_t pcm_channels) noexcept {
    if (scene.sample_rate == 0) return {SceneError::invalid_sample_rate, 0, 0};
    for (std::size_t i = 0; i < scene.objects.size(); ++i) {
        const auto& object = scene.objects[i];
        if (object.pcm_channel >= pcm_channels) return {SceneError::invalid_pcm_channel, i, 0};
        for (std::size_t j = 0; j < i; ++j) {
            if (scene.objects[j].id == object.id) return {SceneError::duplicate_object_id, i, 0};
            if (scene.objects[j].pcm_channel == object.pcm_channel)
                return {SceneError::duplicate_pcm_channel, i, 0};
        }
        for (std::size_t j = 0; j < object.segments.size(); ++j) {
            const auto& segment = object.segments[j];
            if (segment.begin_frame >= segment.end_frame) return {SceneError::invalid_interval, i, j};
            if (j != 0 && segment.begin_frame < object.segments[j - 1].end_frame)
                return {SceneError::overlapping_segments, i, j};
            if (!valid_state(segment.first) || !valid_state(segment.last))
                return {SceneError::invalid_state, i, j};
        }
    }
    return {};
}

std::optional<ObjectState> sample_object(const ObjectTrack& track, std::int64_t frame) noexcept {
    auto it = std::upper_bound(track.segments.begin(), track.segments.end(), frame,
                              [](auto time, const auto& segment) { return time < segment.begin_frame; });
    if (it == track.segments.begin()) return std::nullopt;
    --it;
    if (frame >= it->end_frame) return std::nullopt;
    const double fraction = static_cast<double>(frame_distance(frame, it->begin_frame))
                          / static_cast<double>(frame_distance(it->end_frame, it->begin_frame));
    return ObjectState{{std::lerp(it->first.position.x, it->last.position.x, fraction),
                        std::lerp(it->first.position.y, it->last.position.y, fraction),
                        std::lerp(it->first.position.z, it->last.position.z, fraction)},
                       std::lerp(it->first.gain, it->last.gain, fraction)};
}

} // namespace ooa
