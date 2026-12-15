// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ooa::dts::lbr {

using Bytes = std::span<const std::uint8_t>;
using Chunks = std::array<Bytes, 128>;
enum class Mix { original, embedded_stereo };

struct Initialization {
    unsigned rate{}, groups{}, version{}, flags{}, original_bitrate{}, scaled_bitrate{};
};

// ExSS navigation has checked the sync word, format and header size.
// The structural probe also works without decoder tables.
Initialization read_initialization(std::span<const std::uint8_t, 16> header);
Chunks frame_chunks(Bytes data, unsigned pair_count = 16);

} // namespace ooa::dts::lbr
