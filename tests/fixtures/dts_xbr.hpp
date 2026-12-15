// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

namespace dts_fixture {

// TS 102 114 §6.3. Each 256-sample subframe corrects band 0 on the
// left and band 1 on the right. V5 code 312 represents four zeros.
inline Bytes xbr(unsigned frame) {
    Bits samples;
    constexpr unsigned digit[]{1, 5, 25, 125};
    for (unsigned sf = 0; sf < 2; ++sf) {
        samples.put(4, 0); // Two-bit ABITSH on both channels.
        samples.put(8, 0b10000010); // (2,0), (0,2)
        samples.put(6, 0x3f);
        samples.put(7, 98 + frame); samples.put(7, 100 + sf);
        samples.put(10, 312 + digit[(frame + sf) % 4]); samples.put(10, 312);
        samples.put(10, 312); samples.put(10, 312 - digit[(frame + sf + 2) % 4]);
        samples.put(16, 0xffff);
    }

    Bits layer;
    layer.put(32, 0x655e315e); layer.put(6, 11); layer.put(2, 0);
    layer.put(14, static_cast<unsigned>(samples.data.size()) - 1);
    layer.put(1, 0); layer.put(3, 1); // One stereo set without transients.
    layer.put(2, 0); layer.put(5, 1); layer.put(5, 1);
    layer.data.resize(10);
    layer.crc(4);
    layer.data.insert(layer.data.end(), samples.data.begin(), samples.data.end());
    while (layer.data.size() % 4) layer.data.push_back(0);

    // Table 7-15. ExSS 0 carries one 24-bit stereo asset with Core + XBR.
    const auto size = static_cast<unsigned>(layer.data.size());
    Bits exss;
    exss.put(32, 0x64582025); exss.put(11, 0); exss.put(8, 35); exss.put(16, size + 35);
    exss.put(1, 1); exss.put(2, 2); exss.put(3, 0); exss.put(7, 0);
    exss.put(1, 1); exss.put(8, 1); exss.put(1, 0); exss.put(16, size - 1);
    const auto end = exss.count + 16 * 8;
    exss.put(9, 15); exss.put(6, 0); exss.put(5, 23); exss.put(4, 12); exss.put(8, 1);
    exss.put(2, 3); exss.put(2, 2); exss.put(12, 2); exss.put(3, 0);
    exss.put(4, 0); exss.put(12, 0x21); exss.put(14, size - 1);
    while (exss.count < end) exss.put(1, 0);
    exss.put(1, 1);
    exss.data.resize(34);
    exss.crc(5);

    auto bytes = core();
    bytes.insert(bytes.end(), exss.data.begin(), exss.data.end());
    bytes.insert(bytes.end(), layer.data.begin(), layer.data.end());
    return bytes;
}

} // namespace dts_fixture
