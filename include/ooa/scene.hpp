// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/speaker_layout.hpp"

namespace ooa {

// Internal C++ prototype; the public scene contract and ABI remain in design.
// Object IDs identify tracks in this scene, independently of PCM channel indices
// and of any authoring stem identity. A format adapter establishes that binding.
struct ObjectState {
    CartesianPosition position;
    // Linear amplitude; 0 is silence and 1 is unity. No implicit distance gain.
    double gain{1.0};
};

struct ObjectSegment {
    // Sample frames in the scene's sample_rate, relative to one stream epoch.
    // The interval is [begin_frame, end_frame). Negative preroll is valid.
    std::int64_t begin_frame{};
    std::int64_t end_frame{};
    ObjectState first;
    // Value approached at end_frame; the next segment owns that exact frame.
    ObjectState last;
};

struct ObjectTrack {
    std::uint32_t id{};
    std::size_t pcm_channel{};
    std::vector<ObjectSegment> segments;
};

struct ObjectScene {
    std::uint32_t sample_rate{};
    std::vector<ObjectTrack> objects;
};

enum class SceneError {
    none, invalid_sample_rate, invalid_pcm_channel, duplicate_object_id,
    duplicate_pcm_channel, invalid_interval, overlapping_segments, invalid_state
};

struct SceneValidation {
    SceneError error{SceneError::none};
    std::size_t object_index{};
    std::size_t segment_index{};
    explicit operator bool() const noexcept { return error == SceneError::none; }
};

// Setup/worker validation. Each track binds exactly one distinct PCM channel.
// Extra PCM channels may belong to beds; an empty scene carries no objects.
SceneValidation validate_scene(const ObjectScene& scene, std::size_t pcm_channels) noexcept;

// The track must belong to a validated, unchanged scene. Allocation-free O(log N).
// Linear Cartesian motion and linear amplitude interpolation; gaps yield nullopt.
// These are OOA scene semantics, separate from ADM's loudspeaker-gain ramps.
std::optional<ObjectState> sample_object(const ObjectTrack& track, std::int64_t frame) noexcept;

} // namespace ooa
