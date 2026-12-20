// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cpe.hpp"
#include <ooa/speaker_layout.hpp>

#include <cstdint>

namespace ooa::mpegh {

struct FdResult {
    std::string_view error{};
    bool ready{}, independent{};
    std::span<float> pcm{}; // Interleaved in speakers() order until the next frame.
    unsigned preroll_count{}, trim_start{}, trim_end{};
};

// A worker handles one main programme at a time. Raw samples use an
// out-of-band configuration. MHAS carries its configuration in packets.
class FdDecoder {
public:
    explicit FdDecoder(bool bed = false) : bed_(bed) {}
    [[nodiscard]] bool bed_enabled() const noexcept { return bed_; }
    [[nodiscard]] unsigned cicp_layout() const noexcept { return layout_; }
    [[nodiscard]] std::span<const std::uint32_t> cicp_speakers() const noexcept { return indices_; }
    [[nodiscard]] std::span<const SpeakerRole> speakers() const noexcept { return speakers_; }
    [[nodiscard]] unsigned channels() const noexcept { return static_cast<unsigned>(speakers_.size()); }
    using Bytes = std::span<const std::uint8_t>;
    [[nodiscard]] std::string_view configure(Bytes raw_config);
    [[nodiscard]] FdResult decode(Bytes raw_frame);
    [[nodiscard]] FdResult push(const MhasPacket&, std::uint64_t offset);
    // An indexed mhm1 reader has already inspected the packet in context.
    [[nodiscard]] FdResult accept(const MhasPacket&, const MpeghEvent&);
    [[nodiscard]] std::string_view finish() const noexcept;
    void reset() noexcept;

private:
    std::string_view set_config(Bytes bytes, const MpeghConfig&);
    FdResult frame(Bytes bytes, const MpeghEvent&);
    MpeghStream stream_;
    bool bed_;
    unsigned layout_{};
    std::vector<std::uint32_t> indices_;
    std::vector<SpeakerRole> speakers_;
    std::optional<FdChannels> core_;
    std::vector<float> samples_;
    std::vector<std::uint8_t> config_;
    std::optional<MpeghConfig> raw_;
    std::uint64_t label_{};
    bool started_{};
};

} // namespace ooa::mpegh
