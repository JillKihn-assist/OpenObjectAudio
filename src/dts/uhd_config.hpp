// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ooa::dts {

// ETSI TS 103 491 Annex B signalling. Frame duration uses the base clock.
struct UhdConfig {
    unsigned profile{}, frame_ticks{}, max_payload{}, presentations{};
    unsigned channel_mask{}, clock_rate{}, sample_rate{}, representation{};
    unsigned stream_index{}, waveforms{}, data_reference_index{};
    using Tag = std::array<std::uint8_t, 16>;
    std::array<std::optional<Tag>, 32> presentation_tags{};
};

struct UhdConfigResult {
    UhdConfig config{};
    std::string_view error{};
    std::size_t offset{}; // Byte within the AudioSampleEntry body on failure.
    explicit operator bool() const noexcept { return error.empty(); }
};

// entry starts immediately after the sample entry box header.
[[nodiscard]] UhdConfigResult parse_uhd_config(std::string_view fourcc,
                                              std::span<const std::uint8_t> entry) noexcept;

} // namespace ooa::dts
