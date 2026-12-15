// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_hoa.hpp"

namespace dts_uhd_fixture {

enum class Interaction { plain, loudness, adjustable };

// TS 103 491 Tables 7-22, 7-24 and 7-25. The same dialogue object is
// centred at unity in all streams. Only the first AU carries its settings.
inline Bytes interaction_frame(Interaction kind, unsigned au, bool vertical = false) {
    const bool sync = au == 0;
    const bool adjustable = kind == Interaction::adjustable;
    auto md = group_data::header(sync, {7});
    if (sync) {
        md.put(3, 0b101); // Dynamic and active.
        md.put(3, 6); md.put(3, 5); // One point per waveform, importance 5.
        md.put(2, 3); md.put(3, 6); // Short type descriptor, dialogue.
        uhd_fixture::variable(md, 3, {1, 4, 4, 8});
        uhd_fixture::variable(md, 0, {3, 3, 4, 8});
        md.put(1, kind != Interaction::plain);
        if (kind != Interaction::plain) {
            md.put(6, adjustable ? 0 : 63); // -61 or 0 dB.
            md.put(1, adjustable); md.put(1, !adjustable); // Replaced / similar.
        }
        md.put(1, adjustable);
        if (adjustable) {
            md.put(1, 1); // Explicit limits.
            md.put(2, 3); md.put(3, 7); // +12 dB through full mute.
            md.put(3, vertical ? 0 : 3); // Azimuth fixed or ±45°.
            md.put(3, vertical ? 6 : 2); // Elevation ±120° or ±30°.
        }
        md.put(2, 0); md.put(2, 0); // One waveform, basic rendering.
        md.put(4, 0); // Default gain, radius, azimuth and elevation.
        md.put(1, 0); // Hold at the second tick.
        md.put(2, 3); md.put(5, 0); // Immediate gain changes.
    } else {
        md.put(2, 3); md.put(3, 0); // Active, hold both ticks and smoothing.
    }
    md.put(1, 0); // No extension.
    auto [common, set] = hoa_xll(1, au * 1024);
    return uhd_fixture::frame(sync, {std::move(md.data)},
        {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
        true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true, adjustable);
}

inline Bytes interaction(Interaction kind) {
    Bytes stream;
    for (unsigned au = 0; au < 3; ++au) {
        const auto frame = interaction_frame(kind, au);
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
