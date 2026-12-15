// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_hoa.hpp"

namespace dts_uhd_fixture {

enum class BedMix { mono, stereo, five_one, seven_one, mixed, bed_rem, hoa_rem, bed_smooth, hoa_smooth };

// TS 103 491 Table 7-36. One signed stereo exception set. Encode the
// same target mask at all four widths across the two input formats.
inline void stereo_exception(Bits& md, bool hoa, unsigned tick) {
    if (!hoa) md.put(1, 0); // Applies only to this bed.
    md.put(2, 0); md.put(1, 1);
    if (tick == 0) { md.put(1, 0); md.put(12, 2); }
    else if (tick == 4) { md.put(3, 0b111); md.put(32, 2); }
    else if (hoa) { md.put(3, 0b110); md.put(20, 2); }
    else { md.put(2, 0b10); md.put(16, 2); }
    md.put(1, 0); // Match the stereo bus exactly.
    const auto input = [&](int left, int right) {
        if (tick == 1) std::swap(left, right);
        md.put(2, (left ? 1u : 0u) | (right ? 2u : 0u));
        for (int code : {left, right}) {
            if (!code) continue;
            md.put(1, code < 0);
            md.put(6, static_cast<unsigned>(code < 0 ? -code : code));
        }
    };
    if (tick == 3) {
        // Only C (or A) to the left. Smoothing must decay the missing terms.
        input(60, 0);
        md.put(hoa ? 2 : 8, 0);
    } else if (hoa) {
        // The two original waveforms, before the four-channel adapter.
        input(60, -48); input(54, 60);
    } else {
        // C, L, R, Ls, Rs. LFE1 has no REM row.
        input(54, 54); input(60, 0); input(0, 60); input(48, 0); input(0, -48);
    }
}

// ID 7 spans three AUs with two metadata ticks per AU. The stereo matrix
// reverses on the second tick and returns to its original state in AU 3.
inline Bytes bed(BedMix mix, bool interactive = false) {
    const bool hoa = mix == BedMix::hoa_rem || mix == BedMix::hoa_smooth;
    const bool smooth = mix == BedMix::bed_smooth || mix == BedMix::hoa_smooth;
    const bool rem = hoa || smooth || mix == BedMix::bed_rem;
    // Layout index and waveform count from Table 7-27.
    const unsigned layout = mix == BedMix::mono ? 0 : mix == BedMix::stereo ? 1
                            : mix == BedMix::seven_one ? 5 : 3;
    constexpr unsigned counts[] = {1, 2, 4, 6, 7, 8};
    const unsigned channels = hoa ? 2 : counts[layout];
    constexpr unsigned gains[] = {60, 54, 54, 48, 48, 60};
    Bytes stream;
    for (unsigned au = 0; au < 3; ++au) {
        const bool sync = au == 0;
        const bool point = sync && mix == BedMix::mixed;
        auto md = point ? group_data::header(true, {7, 11}) : group_data::header(sync, {7});
        const auto define = [&](unsigned type, bool fixed) {
            md.put(3, fixed ? 0b111 : 0b101);
            md.put(3, type); md.put(3, 7); md.put(1, 0);
            uhd_fixture::variable(md, 3, {1, 4, 4, 8});
            md.put(6, interactive && !fixed); // Waveform 0, optional default interaction limits.
        };
        if (sync) {
            define(hoa ? 4 : 0, false);
            if (hoa) {
                uhd_fixture::variable(md, 1, {1, 3, 3, 4});
                md.put(3, 3); hoa_matrix(md);
            } else {
                md.put(4, layout);
            }
            if (hoa || channels > 2) md.put(1, rem);
        } else md.put(2, 3); // Active dynamic object.

        for (unsigned tick = 2 * au; tick < 2 * au + 2; ++tick) {
            const bool gain_update = tick == 0 || gains[tick] != gains[tick - 1];
            const bool matrix_update = rem && (sync || tick == 4 || (smooth && tick == 3));
            if (tick == 0) md.put(1, 1); // Gain present.
            else {
                md.put(1, gain_update || matrix_update);
                if (!gain_update && !matrix_update) continue;
            }
            md.put(1, gain_update);
            if (gain_update) md.put(6, gains[tick]);
            if (rem && !sync) md.put(1, matrix_update);
            if (matrix_update) stereo_exception(md, hoa, tick);
        }
        if (rem) {
            // The smooth streams inherit lambda 31 across the first AU
            // boundary, then switch to immediate changes at sample 2048.
            if (sync) { md.put(2, 3); md.put(5, smooth ? 31 : 0); }
            else if (smooth && au == 2) { md.put(1, 1); md.put(5, 0); }
            else md.put(1, 0);
        }
        md.put(1, 0); // No object extension.
        if (point) {
            define(6, true); // ID 11 shares C at unity, fixed at FL.
            md.put(2, 0); md.put(2, 0); // One waveform, basic renderer.
            md.put(3, 1); md.put(8, 100); md.put(2, 0);
            md.put(2, 3); md.put(5, 0); md.put(1, 0);
        }
        auto [common, set] = hoa_xll(channels, au * 1024);
        const auto packet = uhd_fixture::frame(sync, {std::move(md.data)},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
