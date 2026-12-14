// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts_uhd_directory_fixture.hpp"

#include <array>
#include <bit>
#include <optional>
#include <stdexcept>
#include <utility>

namespace dts_uhd_fixture {

using dts_fixture::Bits;
using dts_fixture::Bytes;

// Independent bipolar ramps. Channel 0 changes sign every sample, channel 1
// every two samples. Magnitudes identify the sample across segment boundaries.
inline int sample(unsigned channel, unsigned i) {
    const int magnitude = static_cast<int>((channel ? 9000 : 3000) + i);
    return ((i >> channel) & 1U) ? -magnitude : magnitude;
}

// TS 103 491 V1.2.1 Table 4-2 splits XLL across a common header (0x40)
// and a channel set (0x41), with its NAVI at the end of the latter.
inline std::pair<Bytes, Bytes> xll(unsigned samples = 512, unsigned first_sample = 0, unsigned rate_code = 12) {
    if (!std::has_single_bit(samples) || samples < 512 || samples > 8192)
        throw std::invalid_argument("XLL fixture duration");

    // TS 102 114 V1.6.1 §§8.5.2.2–3. One band, 256 samples per segment,
    // common linear coding, no prediction. Later segments reuse ABIT=16.
    Bytes data;
    Bits navi;
    for (unsigned base = 0; base < samples; base += 256) {
        Bits segment;
        if (base == 0) {
            segment.put(2, 0b10);
            segment.put(4, 0);  // No LPC warm-up samples.
            segment.put(4, 15);
        } else {
            segment.put(1, 1);
        }
        for (unsigned channel = 0; channel < 2; ++channel) {
            for (unsigned i = base; i < base + 256; ++i) {
                const int v = sample(channel, first_sample + i);
                segment.put(16, static_cast<unsigned>(v < 0 ? -2 * v - 1 : 2 * v));
            }
        }
        // §8.4.2 Figure 8-4: one stored size per band/segment/set.
        navi.put(12, static_cast<unsigned>(segment.data.size() - 1));
        data.insert(data.end(), segment.data.begin(), segment.data.end());
    }
    navi.crc();
    data.insert(data.end(), navi.data.begin(), navi.data.end());

    // §8.3.2, non-speaker feeds with no mapping coefficients. Use reserved
    // header bytes to make the full XLL payload a multiple of four bytes.
    Bits set;
    const unsigned header_bytes = 8 + (4 - data.size() % 4) % 4;
    set.put(10, header_bytes - 1);
    set.put(4, 1); set.put(2, 3);   // Two original PCM waveforms.
    set.put(5, 15); set.put(5, 15); // 16-bit resolution and storage.
    set.put(4, rate_code); set.put(4, 0); // No interpolation or replacement.
    set.put(2, 0);                  // No mapping or pairwise decorrelation.
    set.put(8, 0); set.put(4, 0);   // Adaptive and fixed prediction orders.
    set.data.resize(header_bytes - 2);
    set.crc();
    set.data.insert(set.data.end(), data.begin(), data.end());

    // §8.3.1. One set, 256 samples per segment. The header CRC starts at Version.
    Bits common;
    common.put(32, 0x41a29547);
    common.put(4, 0); common.put(8, 15);
    common.put(5, 15); common.put(16, 16 + static_cast<unsigned>(set.data.size()) - 1);
    common.put(4, 0); common.put(4, std::countr_zero(samples / 256)); common.put(4, 8);
    common.put(5, 11); common.put(3, 0); // 12-bit NAVI sizes, no band CRC or split.
    common.put(5, 0);
    common.data.resize(14);
    common.crc(4);
    return {std::move(common.data), std::move(set.data)};
}

// Five-bit lambda codes in waveform order (ID 11, ID 7) in both AUs.
using Smoothing = std::array<unsigned, 2>;

// TS 103 491 §§6.3.3–4, 7.4 and 7.8. Two type-6 objects, one point source
// each. Navigation order deliberately differs from waveform order.
inline Bytes metadata(unsigned ticks, bool top_side = false, Smoothing smoothing = {}) {
    Bits md;
    md.put(8, 0x01); md.put(1, 0); // Presentation 0.
    md.put(4, 1);                  // Two objects, short count code.
    md.put(5, 7); md.put(5, 11);   // Short object IDs.
    md.put(6, 0);                  // No mix scales, distributed or studio metadata.

    const auto object = [&](unsigned waveform, unsigned gain, unsigned azimuth) {
        md.put(3, 0b101); // All renderers, dynamic, active.
        md.put(3, 6); md.put(3, 7); md.put(1, 0); // Type 6, highest priority, unlabelled.
        uhd_fixture::variable(md, 3, {1, 4, 4, 8}); // Logical audio chunk 3.
        md.put(4, waveform); // Short navigation index.
        md.put(2, 0);        // No loudness or interactivity.
        md.put(2, 0);        // One waveform (Table 7-22).
        md.put(2, 0);        // No rendering exceptions or enhanced parameters.

        // §5.2.3.2, Tables 7-32 and 7-34. Gain has a preset (two flags),
        // azimuth has none (one flag). Hold unit radius and zero elevation.
        md.put(2, 3); md.put(6, gain);
        md.put(1, 0);
        md.put(1, 1); md.put(8, azimuth);
        if (top_side) md.put(2, 0b10); // Elevation present, first value is the preset.
        else md.put(1, 0);
        if (ticks >= 1024) {
            md.put(3, 0b101); // Tick 512: hold gain, change direction.
            if (top_side) {
                md.put(8, waveform ? 60 : 180); // ±90°.
                md.put(1, 1); md.put(7, 80);    // +30° elevation.
            } else {
                md.put(8, 240 - azimuth); // Reflect the azimuth.
            }
        }
        for (unsigned t = 1024; t < ticks; t += 512) md.put(1, 0); // Hold the last direction.
        md.put(2, 3); md.put(5, smoothing[waveform]); // Explicit lambda.
        md.put(1, 0); // No extension.
    };
    object(1, 60, 100); // ID 7, unity, -30° (left).
    object(0, 54, 140); // ID 11, 23170/32768, +30° (right).
    // §4.3.3.2 reserved bytes: the 18-byte FTOC and 2-byte MD CRC together
    // occupy five DWORDs. Align the first XLL sync and the next FTOC.
    while (md.data.size() % 4) md.data.push_back(0);
    return md.data;
}

// Independent FTOC clock and XLL rate codes, also used for mismatched headers.
struct Rate {
    unsigned clock_code{2}, shift{}, xll_code{12};
};

inline Bytes frame(unsigned ticks = 512, bool top_side = false, Rate rate = {}, Smoothing smoothing = {}) {
    auto [common, set] = xll(ticks << rate.shift, 0, rate.xll_code);
    return uhd_fixture::frame(true, {metadata(ticks, top_side, smoothing)},
                              {{2, 0x40, std::move(common)}, {3, 0x41, std::move(set)}},
                              true, ticks, rate.clock_code, rate.shift);
}

// Follow the 512-tick sync frame. Reverse the metadata order, preserve
// gains and waveform bindings, and move to the surround pair (§7.8.11.28.3).
inline Bytes surround_update(Rate rate = {}, std::optional<Smoothing> smoothing = {}) {
    Bits md;
    md.put(8, 1); md.put(1, 0); md.put(4, 1);
    md.put(5, 11); md.put(5, 7);
    for (unsigned waveform : {0u, 1u}) {
        md.put(2, 3);     // All renderers, active.
        md.put(3, 0b101); // Update azimuth only.
        md.put(8, waveform ? 47 : 193); // ID 11 at +110°, ID 7 at -110°.
        md.put(1, smoothing.has_value()); // Omission holds each object's lambda.
        if (smoothing) md.put(5, (*smoothing)[waveform]);
        md.put(1, 0); // No extension.
    }
    // Align XLL after the 13-byte predictive FTOC, metadata and its CRC.
    while ((13 + md.data.size() + 2) % 4) md.data.push_back(0);
    const unsigned frames = 512u << rate.shift;
    auto [common, set] = xll(frames, frames, rate.xll_code);
    return uhd_fixture::frame(false, {md.data},
                              {{2, 0x40, std::move(common), false}, {3, 0x41, std::move(set), false}},
                              true);
}

} // namespace dts_uhd_fixture
