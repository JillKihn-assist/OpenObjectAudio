// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_hoa.hpp"

namespace dts_uhd_fixture {

enum class Enhanced { snap, multi, width, arc, rem };

namespace enhanced_data {
// TS 103 491 Table 7-30. Exclusion masks use raw values, without the
// prefix offsets used by the object and waveform indices.
inline void object(Bits& md, Enhanced kind, unsigned snap, unsigned exclude, bool screen,
                   unsigned waveform = 0, bool fixed = false) {
    md.put(3, fixed ? 0b111 : 0b101); md.put(3, kind == Enhanced::multi ? 7 : 6);
    md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    uhd_fixture::variable(md, waveform, {3, 3, 4, 8});
    md.put(2, 0); // No loudness or interaction.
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
}

inline Bits definition(Enhanced kind, unsigned snap, unsigned exclude, bool screen = false) {
    auto md = group_data::header(true, {7});
    object(md, kind, snap, exclude, screen);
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

// TS 103 491 Table 7-34. Cross the horizontal and vertical bounds
// separately, then move behind the listener and back to the centre.
inline void screen_position(Bits& md, unsigned tick) {
    constexpr unsigned azimuth[]{100, 140, 140, 160, 120, 120, 40, 120};
    constexpr unsigned elevation[]{60, 60, 60, 60, 80, 68, 60, 60};
    if (!tick) md.put(1, 0); // Unit radius.
    md.put(1, 1); md.put(8, azimuth[tick]);
    if (!tick) md.put(1, 1); // Elevation present.
    md.put(1, 1); md.put(7, elevation[tick]);
    if (!tick) md.put(3, 0); // No radial or angular extent.
}

inline void radial_position(Bits& md, unsigned tick) {
    constexpr unsigned main[]{0, 16, 16, 32, 40, 16, 48, 32};
    constexpr unsigned aux[]{0, 16, 16, 32, 40, 40, 32, 32};
    const auto parameter = [&](unsigned code, bool update) {
        if (!tick) md.put(1, 1); // Present throughout the sync interval.
        md.put(1, update);
        if (update) md.put(6, code);
    };
    parameter(main[tick], true);
    if (!tick) { md.put(1, 1); md.put(8, 100); md.put(1, 0); } // Fixed FL.
    else md.put(1, 0);
    parameter(aux[tick], !tick || aux[tick] != aux[tick - 1]);
    parameter(tick == 6 ? 13 : 0, tick >= 6); // Width 60 degrees.
    parameter(tick == 6 ? 8 : 0, tick >= 6);  // Height 30 degrees.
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

enum class GeometryCase { screen, radial };

inline Bytes geometry(GeometryCase kind) {
    const bool screen = kind == GeometryCase::screen;
    Bytes stream;
    for (unsigned au = 0; au < 4; ++au) {
        auto md = group_data::header(false, {7});
        if (!au) {
            md.put(5, 0); md.put(1, screen);
            if (screen) {
                // Tables 7-16 and 7-17: 8 m, horizontal 80 degrees, 1.78:1.
                md.put(4, 5); md.put(4, 5); md.put(3, 2);
            }
            enhanced_data::object(md, Enhanced::width, 0, 0, screen);
        } else md.put(2, 3);
        for (unsigned tick = 2 * au; tick < 2 * au + 2; ++tick) {
            if (tick) md.put(1, tick != 2);
            if (tick == 2) continue; // Inherit the previous AU's final position.
            if (screen) enhanced_data::screen_position(md, tick);
            else enhanced_data::radial_position(md, tick);
        }
        if (au) md.put(1, 0);
        else { md.put(2, 3); md.put(5, 0); }
        md.put(1, 0);
        const auto frame = enhanced_data::packet(std::move(md), au);
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    return stream;
}
} // namespace dts_uhd_fixture
