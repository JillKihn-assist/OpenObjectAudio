// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_probe.hpp>
#include <ooa/speaker_layout.hpp>

#include <array>
#include <vector>

namespace ooa::dts {

struct CoreBands {
    bool perfect{}, sum_front{}, sum_surround{};
    std::span<const SpeakerRole> roles;
    // Signed 24-bit values in Core transmission order, then by 32-sample block and band.
    std::vector<std::vector<std::array<std::int32_t, 32>>> channels;
    std::vector<std::int32_t> lfe; // Dequantized, in decimated sample order.
};

// Probed primary Core frame. Throws std::string_view on unsupported or malformed input.
[[nodiscard]] CoreBands decode_core_bands(const DtsFrame& core);

} // namespace ooa::dts
