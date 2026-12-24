// SPDX-License-Identifier: Apache-2.0
// Authored AAC-LC raw_data_blocks for IAMF, one scalefactor band per group.
// At 48 and 44.1 kHz the first band holds four lines for either window length.
#pragma once

#include "iamf_stream.hpp"

#include <cmath>
#include <numbers>

namespace aac_fixture {
using iamf_fixture::Bits;
using iamf_fixture::Bytes;

inline void ics_info(Bits& b, unsigned seq, bool kbd) {
    b.put(1, 0);
    b.put(2, seq);
    b.put(1, kbd);
    if (seq == 2) {
        b.put(4, 1);    // max_sfb
        b.put(7, 0x7f); // one group of eight windows
    } else {
        b.put(6, 1);
        b.put(1, 0); // predictor_data_present
    }
}

inline void channel(Bits& b, unsigned book, unsigned seq, bool kbd, bool right, bool common) {
    const bool short_windows = seq == 2;
    // 2^((global_gain - 100) / 4) / (32768 * window_length) is 1/4 or 1/8.
    b.put(8, (short_windows ? 180 : 192) - (right ? 4 : 0));
    if (!common) ics_info(b, seq, kbd);
    b.put(4, book);
    b.put(short_windows ? 3 : 5, 1); // section length
    if (book == 1) b.put(1, 0);     // scalefactor delta 0
    if (book == 13) b.put(9, 246);  // noise energy = global_gain - 90 + (246 - 256)
    if (book == 14 || book == 15) b.put(6, 57); // intensity position +4
    b.put(3, 0); // pulse, TNS, gain control
    if (book == 1) {
        // HCB 1: [1,0,0,0] and [0,-1,0,0]. Alternate on short windows.
        for (unsigned w = 0; w < (short_windows ? 8u : 1u); ++w)
            b.put(5, (right || w % 2) ? 0x17 : 0x10);
    }
}

inline Bytes mono(unsigned book = 1, unsigned seq = 0, bool kbd = false) {
    Bits b;
    b.put(7, 0); // SCE, tag 0
    channel(b, book, seq, kbd, false, false);
    b.put(3, 7); // ID_END
    return b.bytes;
}

inline Bytes stereo(unsigned left = 1, unsigned right = 1, unsigned ms = 0, bool used = true,
                    bool common = true) {
    Bits b;
    b.put(7, 0x10); // CPE, tag 0
    b.put(1, common);
    if (common) {
        ics_info(b, 0, false);
        b.put(2, ms);
        if (ms == 1) b.put(1, used);
    }
    channel(b, left, 0, false, false, common);
    channel(b, right, 0, false, true, common);
    b.put(3, 7);
    return b.bytes;
}

inline double basis(unsigned n, unsigned k, unsigned length = 1024) {
    return std::cos(std::numbers::pi * (n + 0.5 + length / 2) * (k + 0.5) / length);
}

inline double sine(unsigned n, unsigned length = 1024) {
    return std::sin(std::numbers::pi * (n + 0.5) / (2 * length));
}
} // namespace aac_fixture
