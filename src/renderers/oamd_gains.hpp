// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd_renderer.hpp>
#include "../oamd_isf_format.hpp"

namespace ooa::oamd_render {
using Matrix = std::vector<std::vector<float>>; // [bound input slot][actual output plane]

struct Target {
    SpeakerLayout layout;
    std::array<Matrix, detail::isf_rings.size()> isf; // [format][canonical M/U/L/Z row][target plane]
    unsigned mid{}, top{}; // S448 surround/rear and upper speaker counts.
    OamdRenderProfile profile{OamdRenderer::profile};
};
[[nodiscard]] std::optional<Target> qualify(SpeakerLayout layout);

[[nodiscard]] OamdRenderError prepare_isf(Target& target, std::span<const OamdIsfMatrixView> tables);
[[nodiscard]] const std::vector<float>* isf_row(const Target& target, OamdIsfSlot slot);
[[nodiscard]] OamdRenderError isf_control_row(const Target& target, OamdIsfSlot slot,
                                              const OamdTrimConfig& trim, bool warp,
                                              std::vector<double>& row);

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
