// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/renderer.hpp>

#include <array>
#include <optional>

namespace ooa::detail {

// A linked level stage on the mixed speaker feeds. The caller prepares
// each input block and retains the detector only on a successful render.
struct MixLevels {
    double reference_db{}, normalization_db{};
    std::optional<std::array<double, 7>> curve;
    std::optional<std::array<double, 6>> smoothing;
    std::optional<double> power;
    double min_db{}, max_db{};

    [[nodiscard]] bool apply(RenderedAudio&) noexcept;

    template<class Renderer>
    RenderResult render(Renderer& renderer, const SceneFrame& frame) {
        return renderer.process_with_levels(frame, this);
    }
};

} // namespace ooa::detail
