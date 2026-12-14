// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_object_stream.hpp"

#include <algorithm>

namespace dts_uhd_fixture {

struct Split {
    unsigned precision{20};
    std::array<unsigned, 2> low{3, 7};
    bool fixed{};
    unsigned storage{24};
    std::optional<unsigned> declared_low_bytes{};
    unsigned band_crc{};
    std::array<unsigned, 2> discarded{};
};

// Signed source PCM prior to prediction or splitting. Both signals visit
// the extrema and cross zero at different positions in the frame.
inline int split_sample(unsigned ch, unsigned i, unsigned precision = 20) {
    const int peak = 1 << (precision - 1);
    const unsigned phase = (i + 73 * ch) % 512;
    const int edges[]{-peak, peak - 1, -1, 0, 1};
    if (phase < 5) return edges[phase];
    return static_cast<int>((phase * (ch ? 65437U : 37331U)) % (1U << precision)) - peak;
}

// TS 102 114 §§8.5–8.6. Two 256-sample segments. Encode the same
// residuals in either an object chunk or an ExSS stereo speaker set.
// MSBs use coded order (1, 0), while LSBs retain source order (0, 1).
inline Bytes split_frame(Split cfg = {}, bool stereo = false) {
    const auto high = [&](unsigned ch, unsigned i) {
        return split_sample(ch, i, cfg.precision) >> cfg.low[ch];
    };
    // One extra signed bit for differences between two high words.
    const unsigned width = cfg.precision + 1 - std::min(cfg.low[0], cfg.low[1]);
    const unsigned abit = cfg.storage == 16 ? 4 : 5;
    const auto width_low = [&](unsigned ch) {
        return cfg.discarded[ch] ? cfg.low[ch] - cfg.discarded[ch] + 1 : cfg.low[ch];
    };
    Bits navi;
    Bytes data;
    for (unsigned base : {0U, 256U}) {
        Bits msb, lsb;
        if (base == 0) {
            msb.put(2, 0b10); // Common linear coding.
            msb.put(abit, 0); msb.put(abit, width - 1);
        } else {
            msb.put(1, 1); // Reuse coding parameters.
        }
        const auto residual = [&](int v) {
            msb.put(width, static_cast<unsigned>(v < 0 ? -2 * v - 1 : 2 * v));
        };
        for (unsigned i = base; i < base + 256; ++i)
            residual(high(1, i) - (i ? high(1, i - 1) : 0));
        for (unsigned i = base; i < base + 256; ++i)
            residual(high(0, i) - high(1, i));
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto mask = (1U << cfg.low[ch]) - 1;
            for (unsigned i = base; i < base + 256; ++i) {
                // Truncation toward zero can carry out of the remaining
                // low word (e.g. −1 with two discarded bits becomes 0).
                const int source = split_sample(ch, i, cfg.precision);
                const auto low = static_cast<unsigned>(source) & mask;
                const auto bias = source < 0 ? (1U << cfg.discarded[ch]) - 1 : 0;
                lsb.put(width_low(ch), (low + bias) >> cfg.discarded[ch]);
            }
        }
        if (cfg.band_crc) msb.crc();
        if (!lsb.data.empty() && cfg.band_crc >= 2) lsb.crc();
        navi.put(12, static_cast<unsigned>(msb.data.size() + lsb.data.size() - 1));
        data.insert(data.end(), msb.data.begin(), msb.data.end());
        data.insert(data.end(), lsb.data.begin(), lsb.data.end());
    }
    navi.crc();

    // Table 8-4. First differences on channel 1, then a unity pair gain
    // (8 in Q3) to restore channel 0 before assembling the low words.
    Bits set;
    set.put(10, 15); set.put(4, 1); set.put(2, 3);
    set.put(5, cfg.precision - 1); set.put(5, cfg.storage - 1);
    set.put(4, 12); set.put(4, 0); // 48 kHz, no replacement.
    if (stereo) {
        set.put(4, 0xb); set.put(11, 6); // Direct L/R.
    } else set.put(1, 0);
    set.put(1, 1); set.put(2, 0b10);
    set.put(1, 1); set.put(7, 16);
    set.put(8, 0); set.put(2, 1); set.put(2, 0);
    set.put(12, cfg.declared_low_bytes.value_or(32 * (width_low(0) + width_low(1))));
    set.put(4, width_low(0)); set.put(4, width_low(1));
    for (auto reduction : cfg.discarded) set.put(4, reduction);
    set.data.resize(14);
    set.crc();
    if (stereo) set.data.insert(set.data.end(), navi.data.begin(), navi.data.end());
    set.data.insert(set.data.end(), data.begin(), data.end());
    if (!stereo) set.data.insert(set.data.end(), navi.data.begin(), navi.data.end());

    Bits common;
    common.put(32, 0x41a29547); common.put(4, 0); common.put(8, 15);
    common.put(5, 15); common.put(16, 15 + static_cast<unsigned>(set.data.size()));
    common.put(4, 0); common.put(4, 1); common.put(4, 8);
    common.put(5, 11); common.put(2, cfg.band_crc); common.put(1, 1);
    common.put(5, stereo ? 10 : 0); common.put(4, cfg.fixed ? cfg.low[0] : 0);
    common.data.resize(14);
    common.crc(4);
    if (stereo) {
        common.data.insert(common.data.end(), set.data.begin(), set.data.end());
        return dts_fixture::wrap_xll(common.data, 2, cfg.storage);
    }
    return uhd_fixture::frame(true, {metadata(512)},
        {{2, 0x40, std::move(common.data)}, {3, 0x41, std::move(set.data)}}, true);
}

} // namespace dts_uhd_fixture
