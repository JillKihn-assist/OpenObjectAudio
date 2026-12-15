// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_probe.hpp>
#include <ooa/speaker_layout.hpp>

#include <array>
#include <vector>

namespace ooa::dts {

using CoreBlock = std::array<std::int32_t, 32>;

struct CoreBands {
    bool perfect{}, sum_front{}, sum_surround{};
    std::span<const SpeakerRole> roles;
    // Signed 24-bit values in Core transmission order, then by 32-sample block and band.
    std::vector<std::vector<CoreBlock>> channels;
    std::vector<std::int32_t> lfe; // Dequantized, in decimated sample order.
};

class CoreSubbands {
public:
    // Probed Core frames of a single programme, in transmission order.
    [[nodiscard]] CoreBands decode(const DtsFrame& core);

private:
    std::vector<std::array<CoreBlock, 4>> history_;
};

} // namespace ooa::dts
