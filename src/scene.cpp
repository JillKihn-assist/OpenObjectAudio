// SPDX-License-Identifier: Apache-2.0
#include "ooa/scene.hpp"
#include "sample_interpolation.hpp"

#include <algorithm>
#include <cmath>

namespace ooa {
namespace {
bool valid_state(const ObjectState& state) noexcept {
    return is_valid(state.position) && std::isfinite(state.gain) && state.gain >= 0.0;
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
    return detail::interpolate_physical(it->first, it->last,
                                        detail::sample_distance(frame, it->end_frame),
                                        detail::sample_distance(it->begin_frame, frame));
}

} // namespace ooa
