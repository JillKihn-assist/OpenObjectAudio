// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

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

// TS 102 114 V1.6.1 Table 9-38, coefficient branch of the ECS chunk.
// Only the coded fields are read. Clause 9.6.6 does not say which coded
// channel a contribution or a scale belongs to, whether a decoder applies
// the values or undoes them, or how the sign is carried, so no decoder
// executes them. `channels` counts coded full-band channels without LFE.
struct DownmixCoefficients {
    unsigned contributor_a{}, contributor_b{}; // Encoded 4-bit indices.
    bool has_contributor_b{};
    std::vector<unsigned> contribution; // Table 9-57 indices.
    bool per_channel{};                 // Otherwise one shared scale.
    std::vector<unsigned> scaling;      // Coded order. With LFE the last is LFE.
};
DownmixCoefficients read_downmix_coefficients(Bytes ecs, unsigned channels, bool lfe, bool multichannel);

// Tables 9-56 and 9-57 agree on indices 0..31. Index 0 is -200 dB.
double downmix_gain_db(unsigned index) noexcept;

} // namespace ooa::dts::lbr
