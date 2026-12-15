// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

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

// Compare the declared ACE layout to the selected Profile 2 sample entry.
// This checks speaker identities independently of coded stream order.
[[nodiscard]] bool matches_ace_layout(const UhdConfig& config, std::span<const Speaker> layout) noexcept;

// TS 103 491 Table B-8 describes the default presentation. Type 7 here
// combines spatial representations, unlike a multipoint object in Table 7-23.
// A mixed presentation may have only one kind active in a particular AU.
// Zero means the default activity is unavailable, including at indexing time.
[[nodiscard]] constexpr bool matches_uhd_representation(const UhdConfig& entry, unsigned active) noexcept {
    switch (entry.representation) {
    case 4: // Ambisonics
    case 6: // 3D objects
        return active == 0 || active == entry.representation;
    case 7:
        return active == 0 || active == 4 || active == 6 || active == 7;
    default:
        return false;
    }
}

} // namespace ooa::dts
