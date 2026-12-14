// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>

namespace ooa::dts {

// ETSI TS 102 114 V1.6.1, Annex B. Include the transmitted CRC in the span.
inline bool valid_crc(std::span<const std::uint8_t> bytes) noexcept {
    unsigned crc = 0xffff;
    for (unsigned byte : bytes) {
        crc ^= byte << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x11021U : 0U);
    }
    return crc == 0;
}

} // namespace ooa::dts
