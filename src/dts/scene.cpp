// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_scene.hpp>

#include <limits>
#include <utility>

namespace ooa {

SceneFrameResult bind_dts_scene(const DtsPcmResult& pcm, std::uint64_t epoch, std::int64_t start_sample) {
    if (!pcm || pcm.speakers.size() != pcm.channels) return {FrameError::invalid_bed, {}};
    if (pcm.pcm.size() != std::uint64_t{pcm.frames} * pcm.channels)
        return {FrameError::invalid_pcm_length, {}};

    if (start_sample > std::numeric_limits<std::int64_t>::max() - pcm.frames)
        return {FrameError::invalid_interval, {}};
    SceneFrameData data;
    data.info = {epoch, pcm.sample_rate, start_sample, pcm.frames, {}};
    data.planes.reserve(pcm.channels + pcm.objects.size());
    DirectSpeakers bed;
    bed.layout.reserve(pcm.channels);
    bed.signals.reserve(pcm.channels);
    for (std::size_t c = 0; c < pcm.channels; ++c) {
        const auto role = pcm.speakers[c];
        const SignalId id{static_cast<std::uint64_t>(role) + 1};
        bed.layout.push_back({role, {}, 0});
        bed.signals.push_back(id);
        auto& plane = data.planes.emplace_back();
        plane.id = id;
        plane.samples.resize(pcm.frames);
        for (std::size_t i = 0; i < pcm.frames; ++i)
            plane.samples[i] = pcm.pcm[i * pcm.channels + c];
    }
    data.elements.push_back({ElementId{1}, std::move(bed)});
    for (const auto& source : pcm.objects) {
        const auto position = to_cartesian({-source.azimuth_degrees, source.elevation_degrees, 1.0});
        if (!position) return {FrameError::invalid_motion, {}};
        const ObjectState state{*position, 1.0};
        const auto id = std::uint64_t{256} + source.index;
        MonoObject object;
        object.signal = SignalId{id};
        object.initial = PhysicalRamp{start_sample, start_sample, state, state};
        object.updates.reserve(source.updates.size());
        for (const auto& update : source.updates) {
            if (update.offset >= pcm.frames) return {FrameError::invalid_interval, {}};
            const auto at = start_sample + update.offset;
            const auto next = to_cartesian({-update.azimuth_degrees, update.elevation_degrees, 1.0});
            if (!next) return {FrameError::invalid_motion, {}};
            const ObjectState target{*next, 1.0};
            object.updates.emplace_back(PhysicalRamp{at, at, target, target});
        }
        data.planes.push_back({object.signal, source.pcm});
        data.elements.push_back({ElementId{id}, std::move(object)});
    }
    return SceneFrame::create(data);
}

} // namespace ooa
