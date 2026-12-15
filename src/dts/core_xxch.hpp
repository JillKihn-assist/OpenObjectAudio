// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

namespace ooa::dts {

struct CorePlane;

struct XxchMix {
    bool embedded{};
    std::int32_t inverse{}; // Q16, shared by all six Core feeds
    std::int32_t weight[6][2]{}; // Q15, destination in speaker mask order, then Lsr/Rsr
};

struct XxchSet {
    BitReader channels; // Bounded to the channel set header before its optional CRC.
    std::span<const std::uint8_t> audio;
};

XxchSet read_xxch(std::span<const std::uint8_t> data, XxchMix& mix);

// Synthesized planes in C, L, R, Lss, Rss, Lsr, Rsr, LFE order.
void restore_xxch(std::span<CorePlane> planes, const XxchMix& mix);

} // namespace ooa::dts
