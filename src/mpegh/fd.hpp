// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cpe.hpp"
#include <ooa/mpegh_stream.hpp>

#include <array>

namespace ooa::mpegh {

struct FdResult {
    std::string_view error{};
    bool ready{}, independent{};
    std::span<float> pcm{}; // Interleaved L,R, valid until the next frame.
    unsigned preroll_count{}, trim_start{}, trim_end{};
};

// A worker handles one main programme at a time. Raw samples use an
// out-of-band configuration. MHAS carries its configuration in packets.
class FdDecoder {
public:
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
    Cpe pair_;
    std::array<float, 2048> samples_;
    std::vector<std::uint8_t> config_;
    std::optional<MpeghConfig> raw_;
    std::uint64_t label_{};
    bool started_{};
};

} // namespace ooa::mpegh
