// SPDX-License-Identifier: Apache-2.0
#pragma once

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

InputMetadata read_metadata(std::span<const std::uint8_t> data, unsigned channels,
                            std::optional<unsigned> classifier, unsigned frame_length,
                            bool independent, ToolConfig& config);

} // namespace ooa::ac4
