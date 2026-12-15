// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <vector>

namespace ooa::dts {

struct CorePlane;

struct XxchMix {
    unsigned first{}, count{}; // Source planes in canonical synthesis order.
    unsigned targets{}; // Core and preceding sets when downmix is embedded.
    std::int32_t inverse{}; // Q16
    std::int32_t weight[8][2]{}; // Q15 per destination plane and set-local source.
};

struct XxchSet {
    XxchMix mix;
    BitReader channels; // Bounded to the channel set header before its optional CRC.
    std::span<const std::uint8_t> audio;
};

std::vector<XxchSet> read_xxch(std::span<const std::uint8_t> data, bool has_lfe);

// Synthesized planes in C, L, R, Lss, Rss, Lsr, Rsr, optional LFE order.
void restore_xxch(std::span<CorePlane> planes, const XxchMix& mix);

} // namespace ooa::dts
