// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts_uhd_directory_fixture.hpp"
#include "dts_uhd_bands.hpp"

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
inline std::pair<Bytes, Bytes> xll(unsigned samples = 512, unsigned first_sample = 0,
                                  unsigned rate_code = 12, bool silence = false) {
    const bool dual = rate_code == 4 || rate_code == 8 || rate_code == 14;
    if (!std::has_single_bit(samples) || samples < 512 || samples > (dual ? 16384u : 8192u))
        throw std::invalid_argument("XLL fixture duration");

    const unsigned band_samples = dual ? samples / 2 : samples;
    const unsigned segment_size = dual && band_samples >= 512 ? 512 : 256;
    const auto value = [=](unsigned channel, unsigned i) { return silence ? 0 : sample(channel, first_sample + i); };
    Bytes data;
    Bits navi;
    if (dual) {
        bands::encode(data, navi, segment_size, {
            bands::analyse(samples, [=](unsigned i) { return value(0, i); }),
            bands::analyse(samples, [=](unsigned i) { return value(1, i); })});
    } else {
        // §§8.5.2.2–3. Common linear coding, no prediction. Later segments reuse ABIT=16.
        for (unsigned base = 0; base < samples; base += segment_size) {
            Bits segment;
            if (base == 0) {
                segment.put(2, 0b10);
                segment.put(4, 0);  // No LPC warm-up samples.
                segment.put(4, 15);
            } else {
                segment.put(1, 1);
            }
            for (unsigned channel = 0; channel < 2; ++channel) {
                for (unsigned i = base; i < base + segment_size; ++i) {
                    const int v = value(channel, i);
                    segment.put(16, static_cast<unsigned>(v < 0 ? -2 * v - 1 : 2 * v));
                }
            }
            navi.put(12, static_cast<unsigned>(segment.data.size() - 1));
            data.insert(data.end(), segment.data.begin(), segment.data.end());
        }
    }
    navi.crc();
    data.insert(data.end(), navi.data.begin(), navi.data.end());

    // §8.3.2, non-speaker feeds with no mapping coefficients. Use reserved
    // header bytes to make the full XLL payload a multiple of four bytes.
    Bits set;
    const unsigned minimum = dual ? 10 : 8;
    const auto header_bytes = static_cast<unsigned>(minimum + (4 - (minimum + data.size()) % 4) % 4);
    set.put(10, header_bytes - 1);
    set.put(4, 1); set.put(2, 3);   // Two original PCM waveforms.
    set.put(5, 15); set.put(5, 15); // 16-bit resolution and storage.
    set.put(4, rate_code); set.put(4, 0); // No interpolation or replacement.
    set.put(1, 0); // No mapping.
    if (dual) set.put(1, 0); // Two bands.
    set.put(13, 0); // No decorrelation or prediction.
    if (dual) set.put(15, 0); // Direct upper band, no split or width adjustment.
    set.data.resize(header_bytes - 2);
    set.crc();
    set.data.insert(set.data.end(), data.begin(), data.end());

    // §8.3.1. Segment lengths and counts are per band.
    Bits common;
    common.put(32, 0x41a29547);
    common.put(4, 0); common.put(8, 15);
    common.put(5, 15); common.put(16, 16 + static_cast<unsigned>(set.data.size()) - 1);
    common.put(4, 0); common.put(4, std::countr_zero(band_samples / segment_size));
    common.put(4, std::countr_zero(segment_size));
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
    // §4.3.3.2 reserved bytes. The packet writer aligns the FTOC
    // separately when the XLL set length needs a wider field.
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
                              true, ticks, rate.clock_code, rate.shift, {uhd_fixture::Presentation{}}, true);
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
    // Preserve the padding for a 13-byte predictive FTOC and 2-byte MD CRC.
    while ((13 + md.data.size() + 2) % 4) md.data.push_back(0);
    const unsigned frames = 512u << rate.shift;
    auto [common, set] = xll(frames, frames, rate.xll_code);
    return uhd_fixture::frame(false, {md.data},
                              {{2, 0x40, std::move(common), false}, {3, 0x41, std::move(set), false}},
                              true, 512, 2, 0, {uhd_fixture::Presentation{}}, true);
}

} // namespace dts_uhd_fixture
