// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_regions.hpp"

namespace ooa::eac3 {

// TS 102 366 E.2.4.4, Tables E.2.2–5. The metadata walk and the decoder
// share the gain map and the escape rule, including a partial final triplet.
struct AhtSyntax {
    static constexpr unsigned width[]{0, 2, 3, 4, 5, 7, 8, 9, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16};
    Bins shift{}; // log2(Gk), relative to the first coded bin

    bool gains(Bits& bits, std::span<const std::uint8_t> hebap) noexcept {
        const auto mode = bits.read(2);
        const unsigned last = mode == 0 ? 0 : mode == 1 ? 11 : 16;
        unsigned triplet = 0, divisor = 0;
        for (std::size_t i = 0; i < hebap.size(); ++i) {
            if (hebap[i] < 8 || hebap[i] > last) continue;
            if (mode == 3) {
                if (!divisor) {
                    triplet = bits.read(5);
                    if (triplet >= 27) return false;
                    divisor = 9;
                }
                shift[i] = static_cast<std::uint8_t>(triplet / divisor % 3);
                divisor /= 3;
            } else if (bits.read()) {
                shift[i] = static_cast<std::uint8_t>(mode);
            }
        }
        return bits.ok();
    }

    struct Code {
        unsigned raw, length;
        bool escaped;
    };

    static Code scalar(Bits& bits, unsigned m, unsigned attenuation) noexcept {
        const unsigned n = m - attenuation;
        const auto code = bits.read(n);
        if (!attenuation || code != (1u << (n - 1))) return {code, n, false};
        const unsigned large = attenuation == 1 ? m - 1 : m;
        return {bits.read(large), large, true};
    }
};

inline bool aht_mantissas(Bits& bits, std::span<const std::uint8_t> hebap) noexcept {
    AhtSyntax syntax;
    if (!syntax.gains(bits, hebap)) return false;
    for (std::size_t i = 0; i < hebap.size(); ++i) {
        const auto m = AhtSyntax::width[hebap[i]];
        if (!syntax.shift[i]) {
            bits.skip(hebap[i] < 8 ? m : 6 * m);
        } else {
            for (int j = 0; j < 6; ++j) AhtSyntax::scalar(bits, m, syntax.shift[i]);
        }
    }
    return bits.ok();
}

// Block zero supplies all six blocks. The other five are consumed in order.
struct AhtState {
    std::array<std::array<std::array<float, 256>, 5>, 7> pending;
};

[[nodiscard]] ParseStatus decode_aht(Bits& bits, const AudioBlock& block, unsigned channel,
                                      AhtState& state, std::array<float, 256>& out) noexcept;

} // namespace ooa::eac3
