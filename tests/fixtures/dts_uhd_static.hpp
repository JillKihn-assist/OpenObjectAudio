// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_hoa.hpp"

namespace dts_uhd_fixture::static_data {

// TS 103 491 Tables 7-8 and 7-9. Three measurements in packing order
// (whole presentation, dialogue, remainder), with a speech curve for medium DRC.
inline Bytes nominal() {
    Bits b;
    b.put(2, 3);
    b.put(6, 28); b.put(2, 3);
    b.put(6, 11); b.put(2, 2);
    b.put(6, 41); b.put(2, 1);
    b.put(2, 0);
    b.put(1, 1); b.put(4, 5); b.put(1, 0);
    b.put(2, 0);
    b.data.resize(6); // Two 3-byte packets.
    return b.data;
}

inline Bytes extended() {
    Bits b;
    b.put(1, 0); b.put(4, 1); // Two measurements with 5-bit asset types.
    b.put(6, 32); b.put(5, 1); b.put(4, 4);
    b.put(6, 0); b.put(5, 10); b.put(4, 5);
    b.put(1, 1); // Offline.
    // Table 7-15. Mixed-radix digits 3,1,2,1,2,2,4.
    b.put(1, 1); b.put(4, 15); b.put(15, 11482);
    b.put(1, 1);
    for (unsigned code : {5u, 44u, 20u, 63u, 33u, 53u}) b.put(6, code);
    b.put(1, 1); b.put(4, 0); b.put(1, 0); // Explicit no compression.
    b.put(2, 0); // Decoder defaults.
    b.data.resize(14);
    return b.data;
}

// Table 7-7. Sync at AUs 0, 2 and 4. The second interval resends
// unchanged nominal data. AU 6 holds the completed extended parameters.
inline Bytes frame(unsigned au, bool single_packet = false) {
    const auto payload = au < 4 ? nominal() : extended();
    const unsigned packet = au < 4 ? au % 2 : au - 4;
    const unsigned count = single_packet ? 1 : 2;
    const unsigned size = static_cast<unsigned>(payload.size()) / count;
    const bool sync = packet == 0;
    auto md = group_data::header(false, {7});
    if (sync) {
        md.put(5, 1); // No presentation scaling, distributed metadata present.
        uhd_fixture::variable(md, count - 1, {0, 6, 9, 12});
        uhd_fixture::variable(md, size - 3, {5, 7, 9, 11});
        if (count > 1) md.put(1, au != 2);
    }
    if (packet < count)
        for (unsigned i = 0; i < size; ++i) md.put(8, payload[packet * size + i]);
    if (sync) {
        md.put(1, 0); // No reference studio.
        md.put(3, 0b101); md.put(3, 6); md.put(3, 7); md.put(1, 0); // Active dynamic point.
        uhd_fixture::variable(md, 3, {1, 4, 4, 8});
        md.put(4, 0); md.put(2, 0); // Waveform 0, no per-object L&D or interaction.
        md.put(2, 0); md.put(2, 0); // One waveform, basic renderer.
        md.put(4, 0); md.put(1, 0); // Unity at centre, hold at tick 512.
        md.put(2, 3); md.put(5, 0); // Instantaneous gain.
    } else {
        md.put(2, 3); md.put(3, 0); // Remain active, retain both points and smoothing.
    }
    md.put(1, 0);
    auto [common, set] = hoa_xll(1, au * 1024);
    return uhd_fixture::frame(sync, {std::move(md.data)},
        {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
        true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true);
}

inline Bytes stream() {
    Bytes bytes;
    for (unsigned au = 0; au < 7; ++au) {
        const auto unit = frame(au);
        bytes.insert(bytes.end(), unit.begin(), unit.end());
    }
    return bytes;
}

} // namespace dts_uhd_fixture::static_data
