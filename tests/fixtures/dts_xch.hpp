// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

#include <algorithm>

namespace dts_fixture {

// TS 102 114 §6.4. The 5.1 compatibility mix and Cs use two 256-sample
// subframes. A moving pulse in Cs is independent of the surround tones.
inline Bytes xch(unsigned frame, CoreWindow window = {}) {
    constexpr unsigned primary = 192, extra = 128;
    auto bytes = core(primary + extra, true, 10 + frame % 5, 13, true, window);
    bytes[10] |= 0x10; // EXT_AUDIO, ID 0
    bytes[11] |= 1;
    bytes[12] |= 0x40; // PCMR = 5 (24-bit ES)
    Bits cs;
    cs.put(32, 0x5a5a5a5a);
    cs.put(10, extra - 1); cs.put(4, 1); cs.put(3, 0);
    cs.put(5, 0); cs.put(5, 1); // Two scalar subbands.
    cs.put(5, 0); cs.put(3, 6); cs.put(3, 6);
    cs.put(24, 0xffffff);
    for (unsigned sf = 0; sf < 2; ++sf) {
        cs.put(2, 0); cs.put(10, 11 << 5); cs.put(7, 110);
        for (unsigned i = 0; i < 8; ++i)
            cs.put(8, i == (frame + sf) % 8 ? (sf ? 256 - 37 : 37) : 0);
        cs.put(16, 0xffff);
    }
    std::ranges::copy(cs.data, bytes.begin() + primary);
    return bytes;
}

} // namespace dts_fixture
