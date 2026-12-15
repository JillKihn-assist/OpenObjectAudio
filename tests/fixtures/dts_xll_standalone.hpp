// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_xll_buffer.hpp"

namespace dts_fixture::standalone {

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
