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
    struct Drc {
        std::array<unsigned, 8> gain_counts{}; // Zero denotes a compression curve.
        unsigned modes{};
    };
    Drc presentation_drc, audio_drc;
    struct Dialogue { unsigned method, channels; };
    std::optional<Dialogue> dialogue;
};

InputMetadata read_metadata(std::span<const std::uint8_t> data, const Ac4Audio& audio,
                            std::optional<unsigned> classifier, unsigned frame_length,
                            bool size_present, ToolConfig& config);

// A version-1 presentation supplies dialnorm and DRC even when the audio
// carries its own version-0 fields. Dialogue and EMDF come from the audio.
// frame_length counts ASF samples in the complete coded audio frame.
InputMetadata read_grouped_metadata(std::span<const std::uint8_t> presentation,
                                    std::span<const std::uint8_t> metadata,
                                    bool pres_independent, const Ac4Audio& audio,
                                    std::optional<unsigned> classifier, unsigned frame_length, ToolConfig& config);

// The audio part of read_grouped_metadata for a further substream of the
// same group. Only dialogue and EMDF are reported.
InputMetadata read_audio_metadata(std::span<const std::uint8_t> metadata, const Ac4Audio& audio,
                                  std::optional<unsigned> classifier, unsigned frame_length, ToolConfig& config);

} // namespace ooa::ac4
