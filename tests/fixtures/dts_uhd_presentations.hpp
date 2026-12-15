// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture {

// TS 103 491 §§4.5.4, 6.3 and 6.4.12. AP1 selects one of the two
// directions of AP0's waveform to accompany the centre. AP2 routes
// that same waveform to the right surround without the centre.
inline Bytes presentations(bool scales = false) {
    Bytes stream;
    std::vector<uhd_fixture::Presentation> aps(3);
    aps[0].selectable = false;
    aps[1].dependencies = aps[1].explicit_lists = 1;
    for (unsigned au = 0; au < 4; ++au) {
        const bool sync = au == 0;
        // AP0 reverses its packing order at AU 2 while the mask holds.
        // Masks 1, 2, 2, 1 therefore select IDs 7, 11, 7, 11.
        aps[1].updates = au == 1 || au == 3;
        aps[1].object_masks[0] = au == 0 || au == 3 ? 1 : 2;
        auto dependent = au < 2 ? group_data::header(false, {7, 11}) : group_data::header(false, {11, 7});
        if (sync) {
            dependent.put(1, 0); // Studio flag only for this non-selectable AP.
            group_data::source(dependent, 1, {100}, 60, false, false);
            group_data::source(dependent, 1, {140}, 60, false, false);
        } else {
            dependent.put(5, 0b10000); // Default silent, hold position and lambda.
            dependent.put(5, 0b10000);
        }
        const auto selectable = [&](unsigned ap, unsigned id, unsigned wave, unsigned azimuth) {
            Bits md;
            md.put(8, 1);
            uhd_fixture::variable(md, ap, {0, 2, 4, 4});
            md.put(4, 0); // One object.
            group_data::id(md, id);
            if (sync) {
                md.put(1, scales); // Table 7-5, only the 11-channel class.
                if (scales) md.put(5, ap == 1 ? 25 : 19);
                md.put(5, 0); // Remaining scales, distributed and studio flags.
                group_data::source(md, wave, {azimuth}, 60, false);
            } else {
                md.put(5, 0b11000); // Active, hold position and lambda.
            }
            return md.data;
        };
        auto [common, set] = xll(512, au * 512);
        const auto packet = uhd_fixture::frame(sync,
            {std::move(dependent.data), selectable(1, 15, 0, 120), selectable(2, 21, 1, 193)},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 512, 2, 0, aps, true);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
