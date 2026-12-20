// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture {

// Both point sources visit all 240 horizontal directions. Object 7 follows
// the grid in order. Object 11 jumps across sectors with gain smoothing.
inline Bytes psr() {
    Bytes stream;
    for (unsigned step = 0; step < 240; ++step) {
        // A new sync interval restarts the 16-bit ramps every 256 ms.
        const unsigned au = step % 24;
        const unsigned jump = (step * 73 + 120) % 240;
        auto md = group_data::header(!au, {7, 11});
        if (!au) {
            group_data::source(md, 1, {step}, 60, false);
            group_data::source(md, 0, {jump}, 60, false, true, 22);
        } else {
            for (const unsigned code : {step, jump}) {
                md.put(5, 0b11101); // Active, update only azimuth.
                md.put(8, code);
                md.put(2, 0); // Keep lambda, no extension.
            }
        }
        const auto packet = group_data::access_unit(std::move(md.data), au);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

// TS 103 584 Tables 34 and 60. Isolate object 7 for the eight virtual
// loudspeaker directions. The other waveform remains on the centre.
inline Bytes psr_virtual() {
    Bytes stream;
    for (unsigned elevation : {90u, 30u}) {
        for (unsigned azimuth : {90u, 150u, 30u, 210u}) {
            auto md = group_data::header(true, {7, 11});
            group_data::source(md, 1, {azimuth}, 60, false, true, 0, elevation);
            group_data::source(md, 0, {120});
            const auto packet = group_data::access_unit(std::move(md.data), 0);
            stream.insert(stream.end(), packet.begin(), packet.end());
        }
    }
    return stream;
}

} // namespace dts_uhd_fixture
