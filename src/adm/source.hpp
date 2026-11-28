// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>

namespace ooa::adm_detail {

struct PcmFormat {
    std::uint32_t sample_rate{};
    std::uint32_t channels{};
    std::uint32_t bits_per_sample{};
    std::uint64_t frame_count{};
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
