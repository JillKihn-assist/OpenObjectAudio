// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_object_stream.hpp"

namespace dts_uhd_fixture {

// TS 103 491 Tables 7-32 and 7-34. Three 2,048-sample AUs at 48 kHz.
// Object 7 shares waveform 1 between five indexed positions. Object 11
// stays at the centre on waveform 0, with no gain smoothing.
inline Bytes point_activity() {
    Bytes result;
    const auto append = [&](Bits& md, unsigned first_sample) {
        const bool sync = first_sample == 0;
        // Align XLL after the FTOC and the metadata CRC.
        while (((sync ? 18 : 13) + md.data.size() + 2) % 4) md.data.push_back(0);
        auto [common, set] = xll(2048, first_sample);
        const auto bytes = uhd_fixture::frame(sync, {md.data},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true, 2048);
        result.insert(result.end(), bytes.begin(), bytes.end());
    };
    const auto start = [](Bits& md, bool sync) {
        md.put(8, 1); md.put(1, 0); md.put(4, sync ? 1 : 0);
        md.put(5, 7);
        if (sync) {
            md.put(5, 11); md.put(6, 0); // Static object 11 is declared only at sync.
        } else {
            md.put(2, 3); // All renderers, active.
        }
    };
    const auto define = [](Bits& md, bool multi) {
        md.put(1, 1); md.put(1, !multi); md.put(1, 1);
        md.put(3, multi ? 7 : 6); md.put(3, 7); md.put(1, 0);
        uhd_fixture::variable(md, 3, {1, 4, 4, 8});
        md.put(4, multi ? 1 : 0); md.put(2, 0); // Waveform, no loudness or interaction.
        if (!multi) md.put(2, 0); // One waveform.
        md.put(2, 0); // Basic renderer.
    };

    Bits first;
    start(first, true);
    define(first, true);
    first.put(2, 3); first.put(6, 54); // 23170/32768.
    uhd_fixture::variable(first, 4, {2, 3, 4, 5});
    // Radius presence for slots 3, 4. Azimuth for all but 1. Elevation for 4.
    constexpr unsigned azimuth[]{100, 120, 140, 47, 193}; // FL C FR SL SR
    for (unsigned i = 5; i-- > 0;) {
        first.put(3, i);
        first.put(1, i >= 3);
        if (i >= 3) first.put(1, 0);
        first.put(1, i != 1);
        if (i != 1) first.put(8, azimuth[i]);
        first.put(1, i == 4);
        if (i == 4) first.put(1, 0);
    }
    // Tick 512. Keep 3, 2 and 0, with the same positions. Slot 3 fits
    // the two-bit index even though only three points are active.
    first.put(2, 2); first.put(3, 2); // Update, hold gain, count = 3.
    first.put(2, 3); first.put(2, 0);
    first.put(2, 2); first.put(1, 0);
    first.put(2, 0); first.put(1, 0);
    // Tick 1,024. Restore 1 and 4 in ascending order and swap SL/SR.
    first.put(2, 2);
    uhd_fixture::variable(first, 4, {2, 3, 4, 5});
    first.put(3, 0); first.put(1, 0);
    first.put(3, 1); // All parameters absent.
    first.put(3, 2); first.put(1, 0);
    first.put(3, 3); first.put(2, 1); first.put(8, 193);
    first.put(3, 4); first.put(1, 1); first.put(6, 32);
    first.put(1, 1); first.put(8, 47); first.put(1, 1); first.put(7, 60);
    first.put(1, 0); // Tick 1,536 holds all five.
    first.put(2, 3); first.put(5, 22); first.put(1, 0); // Lambda 0.9978, no extension.
    define(first, false);
    first.put(7, 0); // Gain and position defaults, then three holds.
    first.put(2, 3); first.put(5, 0); first.put(1, 0);
    append(first, 0);

    Bits fewer;
    start(fewer, false);
    fewer.put(2, 3); fewer.put(6, 48); // Update gain to 16423/32768.
    fewer.put(3, 2); // Count = 3, slots 3, 1, 0 (SR, C, FL).
    fewer.put(2, 3); fewer.put(2, 0);
    fewer.put(2, 1);
    fewer.put(2, 0); fewer.put(1, 0);
    fewer.put(5, 0); // Three holds, unchanged lambda, no extension.
    append(fewer, 2048);

    Bits again;
    start(again, false);
    again.put(2, 2); // Update, hold gain.
    uhd_fixture::variable(again, 4, {2, 3, 4, 5});
    // Reverse order. Slot 4 returns at the last transmitted SL position.
    again.put(3, 4); again.put(3, 0);
    again.put(3, 3); again.put(2, 0);
    again.put(3, 2); again.put(1, 0);
    again.put(3, 1);
    again.put(3, 0); again.put(1, 0);
    again.put(5, 0);
    append(again, 4096);
    return result;
}

} // namespace dts_uhd_fixture
