// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

namespace dts_fixture::ma {

// TS 102 114 Table 8-4. In the stereo fixture the zero bits after the
// speaker mask also encode two direct bands with no prediction or split.
inline void add_upper_band(Bytes& body) {
    // Extend the two 16-bit low-band NAVI entries and replace their CRC.
    constexpr unsigned header = 12;
    Bits navi;
    navi.data.assign(body.begin() + header, body.begin() + header + 4);
    navi.count = 32;
    body.erase(body.begin() + header, body.begin() + header + 6);
    for (unsigned block : {0u, 1u}) {
        Bits data;
        if (block) data.put(1, 1); // Reuse the first segment's parameters.
        else { data.put(2, 2); data.put(5, 0); data.put(5, 15); }
        for (unsigned ch : {2u, 3u})
            for (unsigned i = 0; i < 512; ++i) {
                const int v = sample(ch, block * 512 + i);
                data.put(16, static_cast<unsigned>(v < 0 ? -2 * v - 1 : 2 * v));
            }
        if (!block) {
            data.put(5, 31);
            for (unsigned ch : {4u, 5u})
                for (unsigned i = 0; i < 7; ++i) data.put(32, static_cast<unsigned>(sample(ch, i)));
        }
        navi.put(16, static_cast<unsigned>(data.data.size()) - 1);
        body.insert(body.end(), data.data.begin(), data.data.end());
    }
    navi.crc();
    body.insert(body.begin() + header, navi.data.begin(), navi.data.end());
}

inline Bytes high_rate_bed(unsigned core_code, unsigned code, unsigned reference_clock, bool upper,
                           bool residual, bool initial = true) {
    Bytes body;
    append_sets(body, {{2, 0, 6, residual}}, 24, false, {}, sample, code, 512);
    if (upper) add_upper_band(body);
    const auto xll = xll_frame(body, 1, false, 9);
    const auto hd = wrap_xll(xll, 2, 24, true, true, 512, initial, 0, code, reference_clock);
    auto au = core(192, false, 16, core_code);
    au.insert(au.end(), hd.begin(), hd.end());
    return au;
}

} // namespace dts_fixture::ma
