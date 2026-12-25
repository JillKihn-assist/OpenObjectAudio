// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ooa::ac4 {

struct InputMetadata {
    double dialnorm_dbfs{};
    bool drc{}, dialogue{};
    unsigned emdf_payloads{};
    // Part 2 §6.2.2.3 mixing data of a presentation with several substream
    // groups. Gains are in dB, -infinity for a mute.
    struct Associated {
        double scale_main_db{}, scale_main_centre_db{}, scale_main_front_db{};
        std::optional<double> pan_degrees; // b_associate_is_mono, clockwise from the front.
    };
    std::optional<Associated> associated; // b_associated in this frame.
    // One sg_gain per n_substream_groups (table 70) after b_keep. Empty
    // for a single group.
    std::vector<double> group_gains_db;
};

// The decoder retains DRC and dialogue mode shapes, plus the presentation
// gains needed by the next b_keep. Only the mixer applies those gains.
struct ToolConfig {
    struct Drc {
        std::array<unsigned, 8> gain_counts{}; // Zero denotes a compression curve.
        unsigned modes{};
    };
    Drc presentation_drc, audio_drc;
    struct Dialogue { unsigned method, channels; };
    std::optional<Dialogue> dialogue;
    // §6.3.3.1.23. b_keep reuses these. 0 dB until the first explicit set.
    std::vector<double> group_gains_db;
};

InputMetadata read_metadata(std::span<const std::uint8_t> data, const Ac4Audio& audio,
                            std::optional<unsigned> classifier, unsigned frame_length,
                            bool size_present, ToolConfig& config);

// A version-1 presentation supplies dialnorm and DRC even when the audio
// carries its own version-0 fields. Dialogue and EMDF come from the audio.
// frame_length counts ASF samples in the complete coded audio frame.
// shape supplies pres_ch_mode and b_pres_has_lfe (§6.3.3.1.27). With one
// group it is the audio itself. substream_groups is n_substream_groups.
InputMetadata read_grouped_metadata(std::span<const std::uint8_t> presentation,
                                    std::span<const std::uint8_t> metadata,
                                    bool pres_independent, const Ac4Audio& audio,
                                    std::optional<unsigned> classifier, unsigned frame_length, ToolConfig& config,
                                    const Ac4Audio* shape = nullptr, unsigned substream_groups = 1);

// The audio part of read_grouped_metadata for a further substream of the
// same group. Only dialogue and EMDF are reported.
InputMetadata read_audio_metadata(std::span<const std::uint8_t> metadata, const Ac4Audio& audio,
                                  std::optional<unsigned> classifier, unsigned frame_length, ToolConfig& config);

} // namespace ooa::ac4
