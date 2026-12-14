// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_directory.hpp>
#include <ooa/dts_uhd_objects.hpp>
#include <ooa/scene_frame.hpp>

namespace ooa {

enum class DtsUhdSceneStage { timeline, metadata, audio, binding };

struct DtsUhdSceneResult {
    std::string_view error{};
    std::shared_ptr<const SceneFrame> frame{};
    DtsUhdSceneStage stage{DtsUhdSceneStage::binding}; // Failing step on error.
    explicit operator bool() const noexcept { return frame != nullptr; }
};

// Serial worker. Supply directories from DtsUhdDirectoryProbe in decode
// order. The caller sets the PCM timeline in samples within epoch. Start
// with a sync frame after reset, failure or discontinuity. Each XLL waveform
// has at most one active object. Type 7 points share its SignalId and have distinct
// ElementIds. Active sources use unit radius and
// an explicit smoothing code. A 512-tick step spans 512 or 1024 PCM samples
// at the original or doubled FTOC clock rate, respectively.
//
// ElementId = 1 + 256 * object ID + source index.
// SignalId  = 1 + 256 * logical audio chunk index + XLL channel index.
// Planes carry decoded PCM. Active sources apply linear gain once through
// their PhysicalRamp. Inactive objects contribute no scene elements.
// Within an active type 7 object, temporarily inactive source indices
// retain their ElementId with zero target gain for the smoothing filter.
class DtsUhdSceneDecoder {
public:
    [[nodiscard]] DtsUhdSceneResult decode(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                           std::int64_t start_sample);
    // Diagnostics only. Exposes the source scene before presentation
    // scaling, including tables whose dB interpretation is unresolved.
    [[nodiscard]] DtsUhdSceneResult inspect_unscaled(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                                      std::int64_t start_sample, DtsUhdObjectFrame& metadata);
    // Fork the current prediction history at the same next PCM sample.
    [[nodiscard]] DtsUhdSceneDecoder clone(std::uint64_t epoch) const;
    void reset() noexcept;

private:
    DtsUhdSceneResult read(const DtsUhdDirectory&, std::uint64_t, std::int64_t, DtsUhdObjectFrame*);
    DtsUhdObjects objects_;
    std::uint64_t epoch_{};
    std::optional<std::int64_t> next_sample_;
};

} // namespace ooa
