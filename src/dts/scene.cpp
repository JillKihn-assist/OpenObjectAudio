// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_scene.hpp>

#include <utility>

namespace ooa {

SceneFrameResult bind_dts_scene(const DtsPcmResult& pcm, std::uint64_t epoch, std::int64_t start_sample) {
    if (!pcm || pcm.speakers.size() != pcm.channels) return {FrameError::invalid_bed, {}};
    if (pcm.pcm.size() != std::uint64_t{pcm.frames} * pcm.channels)
        return {FrameError::invalid_pcm_length, {}};

    SceneFrameData data;
    data.info = {epoch, pcm.sample_rate, start_sample, pcm.frames, {}};
    data.planes.reserve(pcm.channels);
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
    return SceneFrame::create(data);
}

} // namespace ooa
