// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "asf_metadata.hpp"
#include "oamd.hpp"
#include "resampler.hpp"
#include "synthesis.hpp"
#include <ooa/ac4_probe.hpp>

#include <optional>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

// SIMPLE/ASF. A worker supplies the validated directory and its complete
// sync frame or MP4 sample. Conversion needs the following frame's leading samples.
class AsfDecoder {
public:
    struct Result {
        std::string_view error{};
        std::vector<float> pcm{}; // Interleaved. Empty during resampler priming.
        InputMetadata input{}; // From the input AU, before any frame buffering.
        std::vector<ObjectUpdate> updates{}; // Same AU as input, when OAMD binding is enabled.
        bool oamd_error{};
    };

    [[nodiscard]] Result decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                bool multichannel = true, bool seven_channel = true);
    // Part 2, one direct dynamic object substream. channels() counts
    // object signals in element output order. channel_mode() is UINT32_MAX.
    [[nodiscard]] Result decode_objects(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                        bool bind_oamd = false);
    [[nodiscard]] std::vector<float> finish();
    [[nodiscard]] unsigned sample_rate() const noexcept { return rate_; }
    [[nodiscard]] unsigned frame_rate_index() const noexcept { return index_; }
    [[nodiscard]] unsigned channels() const noexcept { return static_cast<unsigned>(transforms_.size()); }
    [[nodiscard]] unsigned channel_mode() const noexcept { return mode_; }

private:
    Result decode_audio(const Ac4Inspection& info, const Ac4Group& group,
                        std::span<const std::uint8_t> bytes, bool bind_oamd);
    std::vector<Synthesis> transforms_;
    FrameClock clock_;
    ToolConfig config_;
    OamdState oamd_;
    std::optional<Resampler> resampler_;
    unsigned rate_{}, index_{}, sequence_{}, mode_{};
};

} // namespace ooa::ac4
