// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <vector>

namespace hdmi_fixture {
using Data = std::vector<std::uint8_t>;

inline Data major_sync(bool family_44100 = false) {
    // Synthetic two-channel major from truehd_probe.py. input_timing = -40.
    Data major{
        0x80,0x1b,0xff,0xd8,0xf8,0x72,0x6f,0xba,0x00,0x07,0x80,0x0f,0xb7,0x52,0x00,0x00,
        0x00,0x00,0x8c,0x7f,0x10,0x14,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x4c,0xa0,
        0x20,0x0a,0xf1,0xea,0x00,0x00,0x01,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x02,0xd2,0x80,0xf3,0xd8};
    if (family_44100) {
        major[8] = 0x80;
        major[30] = 0xc9;
        major[31] = 0x9f;
    }
    return major;
}

inline std::vector<Data> mat_units() {
    std::vector<Data> units{major_sync()};
    const auto minor = [](unsigned timing) {
        // 820 bytes with a single unprotected substream.
        Data au{0x01,0x9a,std::uint8_t(timing >> 8),std::uint8_t(timing),0x41,0x97};
        unsigned parity = 15;
        for (auto c : au) parity ^= c ^ (c >> 4);
        au[0] |= std::uint8_t(parity << 4);
        au.resize(820, 0xa1);
        return au;
    };
    units.push_back(minor(437));  // Intersects the middle marker.
    units.push_back(minor(1879)); // Closes two periods and continues into a third.
    return units;
}

} // namespace hdmi_fixture
