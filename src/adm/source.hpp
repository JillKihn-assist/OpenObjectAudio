// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ooa::adm_detail {

inline constexpr std::string_view unassigned_track_format = "AT_00000000_00";

struct PcmFormat {
    std::uint32_t sample_rate{};
    std::uint32_t channels{};
    std::uint32_t bits_per_sample{}; // Container word size.
    std::uint64_t frame_count{};
    bool floating_point{};           // IEEE float rather than integer PCM.
    std::uint32_t valid_bits{};      // Bits carrying signal; zero means the whole word.
    std::uint32_t signal_bits() const noexcept { return valid_bits ? valid_bits : bits_per_sample; }
};

struct ChnaEntry {
    // Physical PCM track numbers are one-based; row is the original zero-based slot.
    std::uint32_t track_index{};
    std::string uid;
    std::string track_ref;
    std::string pack_ref;
    std::uint32_t row{};
};

} // namespace ooa::adm_detail
