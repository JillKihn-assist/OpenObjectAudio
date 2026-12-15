// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace ooa::dts {

struct LbrClock {
    unsigned frames{}, coded_frames{};
    bool operator==(const LbrClock&) const = default;
};

// TS 102 114 Tables 9-7, 9-11 and E.2.2.3.2. The residual grid contains
// 128 samples per coded band. The synthesis clock restores the source rate.
constexpr LbrClock lbr_clock(unsigned rate, unsigned flags = 0x14) noexcept {
    const unsigned nominal = rate < 16000 ? 1024 : rate < 32000 ? 2048 : 4096;
    switch (flags & 0x1c) {
    case 0x04: return {nominal * 3 / 2, nominal};
    case 0x08: return nominal >= 2048 ? LbrClock{nominal, nominal / 2} : LbrClock{};
    case 0x0c: return nominal >= 2048 ? LbrClock{nominal * 3 / 2, nominal / 2} : LbrClock{};
    case 0x10: return nominal == 4096 ? LbrClock{nominal, nominal / 4} : LbrClock{};
    case 0x14: return {nominal, nominal};
    case 0x18: return nominal == 4096 ? LbrClock{nominal, nominal / 8} : LbrClock{};
    default: return {};
    }
}

} // namespace ooa::dts
