// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "asf_metadata.hpp"
#include "resampler.hpp"
#include "synthesis.hpp"
#include <ooa/ac4_probe.hpp>

#include <optional>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

// Part 1 SIMPLE. A worker supplies the validated directory and its complete
// sync frame. Conversion needs the following frame's leading samples.
class AsfDecoder {
public:
    struct Result {
        std::string_view error{};
        std::vector<float> pcm{}; // Interleaved. Empty during resampler priming.
        InputMetadata input{}; // From the input AU, before any frame buffering.
    };

    [[nodiscard]] Result decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                bool multichannel = true, bool seven_channel = true);
    [[nodiscard]] std::vector<float> finish();
    [[nodiscard]] unsigned sample_rate() const noexcept { return rate_; }
    [[nodiscard]] unsigned frame_rate_index() const noexcept { return index_; }
    [[nodiscard]] unsigned channels() const noexcept { return static_cast<unsigned>(transforms_.size()); }
    [[nodiscard]] unsigned channel_mode() const noexcept { return mode_; }

private:
    std::vector<Synthesis> transforms_;
    FrameClock clock_;
    ToolConfig config_;
    std::optional<Resampler> resampler_;
    unsigned rate_{}, index_{}, sequence_{}, mode_{};
};

} // namespace ooa::ac4
