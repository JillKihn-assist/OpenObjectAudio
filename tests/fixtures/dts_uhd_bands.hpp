// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <span>
#include <utility>
#include <vector>

namespace dts_uhd_fixture::bands {

struct Channel {
    std::array<std::vector<unsigned>, 2> codes;
    std::array<std::int64_t, 7> history{};
};

// Invert the Q23 lifting steps in src/dts/xll_synthesis.cpp. Working
// backwards turns each delay into a one-sample lookahead. The final
// state at the start of the frame is already in wire order.
inline Channel analyse(unsigned samples, auto sample) {
    using Wide = std::int64_t;
    constexpr std::pair<int, int> inverse_order[]{
        {4430736, 6928550}, {-2825313, -5074941}, {1696305, 3259333}, {-904476, -1788164},
        {393647, 785564}, {-122631, -245210}, {20577, 41153},
    };
    const auto mul = [](Wide x, int q23) { return (x * q23 + (Wide{1} << 22)) >> 23; };
    const auto code = [](Wide x) { return static_cast<unsigned>(x < 0 ? -2 * x - 1 : 2 * x); };
    Channel ch;
    for (auto& band : ch.codes) band.resize(samples / 2);
    for (unsigned i = samples / 2; i--;) {
        Wide even = sample(2 * i), odd = sample(2 * i + 1);
        odd += mul(even, 6791313);
        even += mul(odd, 183725);
        odd -= even;
        even += mul(odd, 1597295);
        for (unsigned j = 0; j < ch.history.size(); ++j) {
            const auto [t, s] = inverse_order[j];
            std::swap(even, ch.history[j]);
            even += mul(odd, t);
            odd -= mul(even, s);
            even += mul(odd, t);
        }
        const auto v = even - odd;
        const auto u = odd + mul(v, 5931642);
        const auto high = v + mul(u, -11863284);
        ch.codes[0][i] = code(u + mul(high, 1737338));
        ch.codes[1][i] = code(high);
    }
    return ch;
}

// TS 102 114 Table 8-4 and §§8.5.2.2–4. A single 16-bit set has
// four-bit ABIT fields in both bands. Encode wider coefficients using
// Rice k=15. Per-channel allocation keeps 16,384 samples in one chunk.
inline void encode(dts_fixture::Bytes& data, dts_fixture::Bits& navi, unsigned size,
                   const std::array<Channel, 2>& channels) {
    for (unsigned band : {0u, 1u}) {
        for (unsigned start = 0; start < channels[0].codes[band].size(); start += size) {
            dts_fixture::Bits segment;
            if (start) segment.put(1, 0); // New parameters.
            segment.put(1, 0); // Separate coding parameters per channel.
            std::array<unsigned, 2> widths{};
            for (unsigned ch = 0; ch < channels.size(); ++ch) {
                const auto block = std::span(channels[ch].codes[band]).subspan(start, size);
                widths[ch] = std::max<unsigned>(2, std::bit_width(*std::max_element(block.begin(), block.end())));
                segment.put(1, widths[ch] > 16);
                if (widths[ch] > 16) segment.put(1, 0); // Straight Rice.
            }
            for (auto width : widths) {
                if (!start) segment.put(4, 0); // No warm-up samples.
                segment.put(4, width > 16 ? 15 : width - 1);
            }
            for (unsigned ch = 0; ch < channels.size(); ++ch) {
                for (auto word : std::span(channels[ch].codes[band]).subspan(start, size)) {
                    if (widths[ch] > 16) {
                        segment.put((word >> 15) + 1, 1); // Unary quotient and stop bit.
                        segment.put(15, word);
                    } else segment.put(widths[ch], word);
                }
            }
            if (band && !start) {
                segment.put(5, 31);
                for (const auto& channel : channels)
                    for (auto x : channel.history) segment.put(32, static_cast<unsigned>(x));
            }
            navi.put(12, static_cast<unsigned>(segment.data.size() - 1));
            data.insert(data.end(), segment.data.begin(), segment.data.end());
        }
    }
}

} // namespace dts_uhd_fixture::bands
