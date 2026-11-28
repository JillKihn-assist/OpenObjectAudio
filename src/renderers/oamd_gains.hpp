// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd_renderer.hpp>

namespace ooa::oamd_render {
using Matrix = std::vector<std::vector<float>>; // [bound input slot][actual output plane]

struct Target {
    SpeakerLayout layout;
    unsigned mid{}, top{}; // S448 surround/rear and upper speaker counts.
};
[[nodiscard]] std::optional<Target> qualify(SpeakerLayout layout);

// A frame control element applies to the object update carried by its source.
// This also checks unsupported standalone elements before rendering their interval.
[[nodiscard]] OamdRenderError check_source(const std::shared_ptr<const JocBindingMetadata>& source,
                                           OamdRenderDiagnostic& diagnostic);
[[nodiscard]] OamdRenderError endpoint(const Target& target, const std::optional<OamdTargetScreen>& screen,
                                       const JocBoundUpdate& event, Matrix& gains,
                                       OamdRenderDiagnostic& diagnostic);
[[nodiscard]] OamdRenderError compare_controls(const Target& target,
                                               const std::optional<OamdTargetScreen>& screen,
                                               const JocBoundUpdate& event, const Matrix& gains,
                                               const std::shared_ptr<const JocBindingMetadata>& other,
                                               OamdRenderDiagnostic& diagnostic);
} // namespace ooa::oamd_render
