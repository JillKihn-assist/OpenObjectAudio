// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_hoa.hpp"

namespace dts_uhd_fixture {

enum class Enhanced { snap, multi, width, arc, rem };

namespace enhanced_data {
// TS 103 491 Table 7-30. Exclusion masks use raw values, without the
// prefix offsets used by the object and waveform indices.
inline Bits definition(Enhanced kind, unsigned snap, unsigned exclude, bool screen = false) {
    auto md = group_data::header(true, {7});
    md.put(3, 0b101); md.put(3, kind == Enhanced::multi ? 7 : 6);
    md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    md.put(6, 0); // Chunk 3, waveform 0, no loudness or interaction.
    if (kind != Enhanced::multi) md.put(2, 0); // One waveform.
    md.put(1, kind == Enhanced::rem); md.put(1, 1);
    md.put(1, kind == Enhanced::arc);
    md.put(1, snap != 0);
    if (snap) md.put(5, snap);
    if (!exclude) md.put(1, 0);
    else if (exclude < 4096) { md.put(2, 0b10); md.put(12, exclude); }
    else if (exclude < 65536) { md.put(3, 0b110); md.put(16, exclude); }
    else { md.put(3, 0b111); md.put(20, exclude); }
    md.put(1, screen);
    md.put(1, 0); // Unity object gain.
    return md;
}

inline void direction(Bits& md, unsigned azimuth, bool first) {
    if (first) md.put(1, 0); // Unit radius.
    md.put(1, 1); md.put(8, azimuth);
    if (first) md.put(4, 0); // Elevation, auxiliary radius and both spreads absent.
}

inline void positions(Bits& md, Enhanced kind, unsigned tick) {
    if (kind == Enhanced::multi) {
        // Three positions share one signal. Reorder the slots as they move.
        const std::array<unsigned, 3> codes = tick == 3 ? std::array{50u, 124u, 116u}
                                                       : std::array{116u, 124u, 190u};
        uhd_fixture::variable(md, 2, {2, 3, 4, 5});
        for (unsigned i = 0; i < 3; ++i) {
            const unsigned slot = tick == 3 ? 2 - i : i;
            md.put(2, slot);
            direction(md, codes[slot], !tick);
        }
    } else if (kind == Enhanced::width || kind == Enhanced::arc) {
        // Table 7-34. Both angles start at zero. Codes 6 and 7 straddle
        // the grid change from three to six degrees.
        if (!tick) {
            md.put(4, 0); md.put(2, 2); md.put(2, 2);
        } else {
            constexpr unsigned first[]{0, 6, 6, 18, 63, 0};
            constexpr unsigned second[]{0, 7, 7, 13, 33, 0};
            md.put(1, 1); md.put(6, first[tick]);
            md.put(1, 1); md.put(6, second[tick]);
        }
    } else {
        constexpr unsigned azimuth[]{116, 108, 108, 124, 132, 132};
        direction(md, azimuth[tick], !tick);
    }
}

inline Bytes packet(Bits md, unsigned au) {
    const bool sync = !au;
    auto [common, set] = hoa_xll(1, au * 1024);
    return uhd_fixture::frame(sync, {std::move(md.data)},
        {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
        true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true);
}
} // namespace enhanced_data

// 48 kHz, two 512-tick periods per AU. The centre is excluded during
// snapping. For the matrix stream it also receives an explicit REM send.
inline Bytes enhanced(Enhanced kind, unsigned exclude = 1) {
    const bool spread = kind == Enhanced::width || kind == Enhanced::arc;
    Bytes stream;
    for (unsigned au = 0; au < 3; ++au) {
        auto md = au ? group_data::header(false, {7})
                     : enhanced_data::definition(kind, spread ? 0 : 6, spread ? 0 : exclude);
        if (au) md.put(2, 3); // Active.
        for (unsigned tick = au * 2; tick < au * 2 + 2; ++tick) {
            const bool hold = tick == 2 || (!spread && tick == 5) || (kind == Enhanced::multi && tick == 1);
            if (tick) md.put(1, !hold);
            if (hold) continue;
            enhanced_data::positions(md, kind, tick);
            if (kind == Enhanced::rem) {
                if (au) md.put(1, 0); // Keep the last matrix.
                else {
                    md.put(3, 1); md.put(13, 7); md.put(1, 0); // One signed 5.0 matrix.
                    md.put(5, 3); md.put(7, 54); md.put(7, 64 + 54); // +C and -FL.
                }
            }
        }
        if (au) md.put(1, 0);
        else { md.put(2, 3); md.put(5, 0); } // Step changes.
        md.put(1, 0);
        const auto frame = enhanced_data::packet(std::move(md), au);
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    return stream;
}
} // namespace dts_uhd_fixture
