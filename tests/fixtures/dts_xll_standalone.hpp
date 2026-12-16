// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_xll_buffer.hpp"

namespace dts_fixture::standalone {

// §8.6.2.3. Both parallel matrices address L/R. The first folds in
// 24-bit C, the second folds in the 16-bit surrounds. With two -3 dB
// scales their effective Q15 gains are 32767 and ±65536 respectively.
inline Bytes parallel(unsigned au) {
    constexpr unsigned centre[]{473, 473, 473, 473};
    constexpr unsigned surround[]{473, 497, 0, 0, 473, 0, 241, 0};
    Bytes body;
    append_sets(body, {{2, 0, 6},
                       {.channels = 1, .first_channel = 2, .mask = 1, .matrix = centre, .parallel = true},
                       {.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround,
                        .storage = 16, .parallel = true}},
                24, false, {}, [au](unsigned channel, unsigned i) {
                    const unsigned t = i + 1000 * au;
                    if (channel >= 3) return sample(channel, t);
                    const int c = 16 * sample(0, t);
                    if (channel == 2) return c;
                    const int fold = (32767 * c + 16384) >> 15;
                    return sample(channel + 1, t) + fold + (channel ? -512 : 512) * sample(channel + 3, t);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    return wrap_xll(xll_frame(body, 3), 6, 24);
}

// Two stereo versions share the same speaker positions. Each XLL
// frame independently selects its version, including on a cold seek.
inline Bytes alternates() {
    Bytes stream;
    for (bool second : {false, true, true, false}) {
        Bytes body;
        append_sets(body, {{.channels=2, .first_channel=0, .mask=6, .replacement=1, .active=!second},
                           {.channels=2, .first_channel=2, .mask=6, .primary=true, .replacement=1, .active=second}},
                    24);
        const auto au = wrap_xll(xll_frame(body, 2), 2, 24);
        stream.insert(stream.end(), au.begin(), au.end());
    }
    return stream;
}

// Assign a different signed ramp to each channel and presentation time.
// Index each waveform by the AU where it is due, even if sent earlier.
inline Bytes waveform(unsigned channels, unsigned au, bool residual = false, bool high = false) {
    Bytes body;
    append_sets(body, {{channels, 0, bed_masks(channels).speakers, residual}}, 24, false, {},
        [au](unsigned channel, unsigned i) {
            const auto value = static_cast<int>((channel + 1) * 1301 + au * 10000 + i);
            return i % 2 ? -value : value;
        }, high ? 13 : 12, high ? 512 : 256);
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, 1, false, high ? 9 : 8);
}

inline std::vector<Bytes> delayed() {
    const auto first = waveform(6, 1);
    const pbr::View data(first);
    return {
        pbr::packet({}, data.first(8), {.channels=6, .delay=1}),
        pbr::packet({}, data.subspan(8), {.static_fields=false, .sync=false}),
        pbr::packet({}, waveform(6, 2), {.static_fields=false})
    };
}

inline std::vector<Bytes> switched() {
    // The first switch has a complete XLL frame. The second splits a
    // common header and takes two more AUs before XLL can resume.
    const auto first = waveform(8, 6);
    const pbr::View data(first);
    return {
        pbr::packet({}, waveform(8, 0)),
        pbr::packet({}, waveform(8, 1), {.id=1}),
        pbr::packet({}, waveform(8, 2), {.static_fields=false, .id=1}),
        pbr::packet({}, waveform(8, 3), {.static_fields=false, .id=1}),
        pbr::packet({}, data.first(4), {.delay=2, .id=2}),
        pbr::packet({}, data.subspan(4, 8), {.static_fields=false, .sync=false, .id=2}),
        pbr::packet({}, data.subspan(12), {.static_fields=false, .sync=false, .id=2}),
        pbr::packet({}, waveform(8, 7), {.static_fields=false, .id=2})
    };
}

} // namespace dts_fixture::standalone
