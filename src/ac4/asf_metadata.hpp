// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace ooa::ac4 {

struct InputMetadata {
    double dialnorm_dbfs{};
    bool drc{}, dialogue{};
    unsigned emdf_payloads{};
};

// Only the mode shapes carry over to dependent frames. The output is
// pre-gain PCM and does not require a history of gain or dialogue values.
struct ToolConfig {
    std::array<unsigned, 8> gain_counts{}; // Zero denotes a compression curve.
    unsigned modes{};
    struct Dialogue { unsigned method, channels; };
    std::optional<Dialogue> dialogue;
};

InputMetadata read_metadata(std::span<const std::uint8_t> data, const Ac4Audio& audio,
                            std::optional<unsigned> classifier, unsigned frame_length,
                            bool size_present, ToolConfig& config);

// Version 1 uses separate presentation (dialnorm and DRC) and audio
// (dialogue and EMDF) payloads with independent history boundaries.
// frame_length counts ASF samples in the complete coded audio frame.
InputMetadata read_grouped_metadata(std::span<const std::uint8_t> presentation,
                                    std::span<const std::uint8_t> metadata,
                                    bool pres_independent, const Ac4Audio& audio,
                                    unsigned frame_length, ToolConfig& config);

} // namespace ooa::ac4
