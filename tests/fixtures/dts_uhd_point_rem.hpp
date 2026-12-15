// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_bed.hpp"

namespace dts_uhd_fixture {
namespace point_rem_data {

inline Bits definition(bool multi, bool interactive = false) {
    auto md = group_data::header(true, {7});
    md.put(3, 0b101); // Dynamic, active.
    md.put(3, multi ? 7 : 6); md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    md.put(5, 0); // First waveform 0, no loudness.
    md.put(1, interactive);
    if (interactive) {
        md.put(1, 1); md.put(2, 0); md.put(3, 3); // Attenuate up to 9 dB.
        md.put(3, 2); md.put(3, 2); // ±30° in both directions.
    }
    if (!multi) uhd_fixture::variable(md, 1, {1, 3, 3, 4}); // Two waveforms.
    return md;
}

inline void positions(Bits& md, bool multi, unsigned tick) {
    const auto point = [&](unsigned slot) {
        constexpr unsigned azimuth[]{120, 100, 140, 47, 193}; // C, FL, FR, SL, SR.
        if (!tick) {
            md.put(2, 1); md.put(8, azimuth[slot]); md.put(1, 0);
        } else if (slot == 3 && (tick == 3 || tick == 4)) {
            md.put(1, 1); md.put(8, tick == 3 ? 100 : 47); // SL to FL and back.
        } else md.put(1, 0); // Keep the azimuth.
    };
    if (!multi) {
        point(1); point(2);
        return;
    }
    const auto slots = [&](std::initializer_list<unsigned> order) {
        const auto count = static_cast<unsigned>(order.size());
        uhd_fixture::variable(md, count - 1, {2, 3, 4, 5});
        for (unsigned slot : order) {
            md.put(std::bit_width(count), slot);
            point(slot);
        }
    };
    if (!tick) slots({4, 0, 3, 2, 1});
    else if (tick == 1) slots({3, 1, 2});
    else if (tick == 3) slots({2, 3, 1});
    else slots({0, 1, 2, 3, 4});
}

// Table 7-36 counts a shared waveform once, even when slot 0 is absent.
inline void mono_exception(Bits& md, unsigned tick) {
    md.put(2, 0); md.put(1, 1); // One signed matrix.
    if (tick == 3) {
        md.put(13, 7); md.put(1, 0); // Exact 5.0, C only and inverted.
        md.put(5, 1); md.put(7, 64 + 60);
    } else {
        md.put(13, 2); md.put(1, 0); // Exact stereo, opposite polarities.
        md.put(2, 3);
        md.put(7, tick == 1 ? 64 + 54 : 54);
        md.put(7, tick == 1 ? 54 : 64 + 54);
    }
}

} // namespace point_rem_data

// Three 48 kHz AUs with two 512-sample periods each. Type 6 shares the
// two-input matrix and ramps of hoa-smooth. Type 7 has one XLL signal.
inline Bytes point_rem(bool multi, unsigned smoothing, bool interactive = false) {
    constexpr unsigned gains[] = {60, 54, 54, 48, 48, 60};
    Bytes stream;
    for (unsigned au = 0; au < 3; ++au) {
        const bool sync = !au;
        auto md = sync ? point_rem_data::definition(multi, interactive) : group_data::header(false, {7});
        md.put(2, sync ? 0b10 : 0b11); // Basic renderer with REM, then active.
        for (unsigned tick = au * 2; tick < au * 2 + 2; ++tick) {
            if (!tick) md.put(1, 1); // Gain present.
            else md.put(1, tick != 2);
            if (tick == 2) continue; // Inherit all metadata from tick 1.
            md.put(1, tick != 4);
            if (tick != 4) md.put(6, gains[tick]);
            point_rem_data::positions(md, multi, tick);
            if (!sync) md.put(1, tick != 5);
            if (tick == 5) continue;
            if (multi) point_rem_data::mono_exception(md, tick);
            else stereo_exception(md, true, tick);
        }
        if (sync) { md.put(2, 3); md.put(5, smoothing); }
        else if (!multi && au == 2) { md.put(1, 1); md.put(5, 0); }
        else md.put(1, 0);
        md.put(1, 0); // No extension.
        auto [common, set] = hoa_xll(multi ? 1 : 2, au * 1024);
        const auto packet = uhd_fixture::frame(sync, {std::move(md.data)},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true, interactive);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
