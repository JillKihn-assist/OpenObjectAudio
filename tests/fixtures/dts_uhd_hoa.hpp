// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture {

// One 48 kHz XLL set. Four 256-sample segments keep the NAVI at the end
// of the 0x41 chunk. Wider sets need 16-bit segment sizes and room for
// each channel's prediction fields. The matrix case uses the stereo pair.
inline std::pair<Bytes, Bytes> hoa_xll(unsigned channels, unsigned first_sample = 0) {
    if (channels == 2) return xll(1024, first_sample);
    if (channels < 3 || channels > 9) throw std::invalid_argument("HOA fixture channel count");
    Bits set, navi;
    set.put(10, 16); // 17-byte header + 5 bytes of segment overhead + 10-byte NAVI.
    set.put(4, channels - 1); set.put(channels, (1u << channels) - 1);
    set.put(5, 15); set.put(5, 15); set.put(4, 12); // 16-bit samples at 48 kHz.
    set.put(6, 0); // No interpolation, replacement, mapping or decorrelation.
    for (unsigned ch = 0; ch < channels; ++ch) set.put(6, 0);
    set.data.resize(15);
    set.crc();
    for (unsigned base = 0; base < 1024; base += 256) {
        Bits segment;
        if (!base) {
            segment.put(2, 2); // Common linear coding.
            segment.put(4, 0); segment.put(4, 15);
        } else segment.put(1, 1); // Reuse the coding parameters.
        for (unsigned ch = 0; ch < channels; ++ch) {
            for (unsigned i = 0; i < 256; ++i) {
                const unsigned t = first_sample + base + i;
                const unsigned magnitude = 1000 * (ch + 1) + t;
                segment.put(16, 2 * magnitude - ((t >> ch) & 1u));
            }
        }
        navi.put(16, static_cast<unsigned>(segment.data.size() - 1));
        set.data.insert(set.data.end(), segment.data.begin(), segment.data.end());
    }
    navi.crc();
    set.data.insert(set.data.end(), navi.data.begin(), navi.data.end());
    Bits common;
    common.put(32, 0x41a29547); common.put(4, 0); common.put(8, 15);
    common.put(5, 15); common.put(16, 15 + static_cast<unsigned>(set.data.size()));
    common.put(4, 0); common.put(4, 2); common.put(4, 8);
    common.put(5, 15); common.put(8, 0);
    common.data.resize(14);
    common.crc(4);
    return {std::move(common.data), std::move(set.data)};
}

// TS 103 491 Table 7-31. The mask's low bit selects W. Columns A and B
// give W=32846(A+B), Y=46340(A-B), Z=0, X=-32846B, all divided by 32768.
inline void hoa_matrix(Bits& md) {
    md.put(2, 0); // First order.
    md.put(4, 0b0011); md.put(7, 48); md.put(7, 54);
    md.put(4, 0b1011); md.put(7, 48); md.put(7, 64 + 54); md.put(7, 64 + 48);
}

// Three 1,024-sample AUs. ID 7 uses every source waveform. Static point
// ID 11 shares the first waveform without the HOA adapter or its gain.
inline Bytes hoa(unsigned adapter, unsigned channels, bool point_active = false) {
    Bytes stream;
    constexpr unsigned gains[] = {54, 48, 60};
    for (unsigned au = 0; au < 3; ++au) {
        const bool sync = au == 0;
        auto md = sync ? group_data::header(true, {7, 11}) : group_data::header(false, {7});
        const auto define = [&](unsigned type, unsigned count) {
            md.put(3, type == 4 ? 0b101 : 0b110 | unsigned(point_active));
            md.put(3, type); md.put(3, 7); md.put(1, 0);
            uhd_fixture::variable(md, 3, {1, 4, 4, 8}); // Logical chunk 3.
            md.put(6, 0); // Start at waveform 0, no loudness or interaction.
            uhd_fixture::variable(md, count - 1, {1, 3, 3, 4});
        };
        if (sync) {
            define(4, channels);
            md.put(3, adapter);
            if (adapter == 3) hoa_matrix(md);
            md.put(1, 0); // No rendering exception matrix.
            md.put(2, 3); md.put(6, 60); // Initial unity gain.
        } else {
            md.put(2, 3); md.put(1, 0); // Active, inherit the last gain at tick zero.
        }
        md.put(2, 3); md.put(6, gains[au]); md.put(1, 0); // Tick 512, no extension.
        if (sync) {
            define(6, 1);
            md.put(2, 0); md.put(3, 1); md.put(8, 100); // Unity at FL.
            md.put(2, 0); // Zero elevation, then hold at tick 512.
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
