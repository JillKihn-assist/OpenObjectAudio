// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

#include <array>
#include <bit>
#include <numeric>

namespace dts_fixture::mode1 {

inline void append(Bytes& data, const Bytes& suffix) {
    data.insert(data.end(), suffix.begin(), suffix.end());
}

enum class Mapping { rows, position, five_one, components, mixed };

inline void overhead(Bits& b, unsigned gain) {
    b.put(8, 3); b.put(9, 0); b.put(4, 1); b.put(4, 1); b.put(6, 0);
    b.put(1, 1); b.put(6, 61); b.put(1, 0); b.put(3, 3); b.put(16, 0x886b);
    b.put(5, 2); b.put(6, 0); b.put(2, 2); b.put(12, 0x3fa);
    for (unsigned mask : {0x012u, 0x024u, 0x440u, 0x880u}) {
        b.put(12, mask); b.put(6, gain); b.put(6, 61);
    }
    b.crc();
}

inline void coordinates(Bits& b, unsigned azimuth, unsigned elevation) {
    b.put(2, 0); b.put(6, 61); b.put(6, 63); b.put(8, azimuth);
    b.put(7, elevation); b.put(1, 0);
}

// One declaration followed by three waveform positions and a type-3 map.
inline Bytes lcr(std::array<unsigned, 3> positions = {120, 100, 140}) {
    Bits b;
    b.put(32, 0xf14000d0); b.put(12, 0x302); b.put(12, 0x84b); b.put(8, 4);
    b.put(3, 5); b.put(20, 0x81000); b.put(20, 0x00940);
    b.put(4, 3); b.put(7, 32); b.put(2, 3);
    for (unsigned i = 0; i < positions.size(); ++i) {
        coordinates(b, positions[i], 60);
        b.put(2, i == 2 ? 0 : 3);
    }
    overhead(b, 55);
    return b.data;
}

// Per-point reference rows and moving objects are interleaved in D4.
inline Bytes metadata(unsigned count, unsigned frame, unsigned centre = 58,
                      Mapping mapping = Mapping::rows, unsigned options = 32) {
    if (mapping == Mapping::components) return lcr();
    const bool small = mapping == Mapping::five_one;
    const auto derived = [&](unsigned i) {
        return mapping == Mapping::position || (mapping == Mapping::mixed && (i == 1 || i == 4));
    };
    Bits b;
    b.put(8, 241); b.put(8, 64); b.put(12, 13); b.put(4, count - 1);
    b.put(4, 3); b.put(5, 0); b.put(3, small ? 0 : 2);
    b.put(small ? 4 : 12, small ? 15 : 0x84b); b.put(8, 0);
    for (unsigned i = 0; i < count; ++i) {
        b.put(3, small ? 5 : 7); b.put(3, i); b.put(2, !derived(i)); b.put(10, 0);
    }
    const auto position = [&](unsigned azimuth, unsigned elevation, unsigned mask = 0,
                              std::initializer_list<unsigned> codes = {}) {
        const bool implicit = !mask;
        b.put(implicit ? 4 : 3, implicit); b.put(7, implicit ? options : 32); b.put(2, 3);
        coordinates(b, azimuth, elevation);
        if (implicit) return;
        b.put(2, 2); b.put(small ? 6 : 8, mask);
        for (auto gain : codes) b.put(6, gain);
    };
    for (unsigned i = 0; i < count; ++i) {
        if (derived(i)) {
            const bool right = i == count - 1;
            position(frame ? (right ? 140 : 100) : (right ? 143 : 97), frame ? 60 : 68);
        } else if (i == 0) {
            if (!frame) position(120, 77, 7, {centre, 46, 46});
            else if (small) position(100, 60, 2, {61});
            else position(47, 60, 16, {61});
        } else if (i == 1) {
            if (!frame) position(193, 60, 32, {61});
            else position(140, 60, 4, {61});
        } else if (i == 2) {
            if (frame && count == 5) position(140, 60, 4, {61});
            else position(100, 60, 2, {61});
        } else if (i == 3) {
            if (!frame) position(23, 79, 48, {61, 21});
            else position(217, 78, 48, {20, 61});
        } else position(140, 60, 4, {61});
    }
    b.put(1, count == 1 && !small);
    if (count == 1 && !small) {
        b.put(1, 1); b.put(2, 0); b.put(5, 8); b.put(8, 128); b.put(2, 3); b.put(6, 61);
    }
    b.put((8 - b.count % 8) % 8, 0);
    if (small) b.crc();
    else overhead(b, count == 1 ? 61 : 55);
    return b.data;
}

inline int sample(unsigned channel, unsigned index, unsigned frame) {
    const int magnitude = static_cast<int>((channel + 1) * 701 + index + 187 * frame);
    return (index >> channel) & 1 ? -magnitude : magnitude;
}

struct Packing {
    std::array<unsigned, 5> low{}; // Original split points, before bit-width adjustment.
    unsigned fixed{}, crc{}, reduction{};
};

// Self-authored signed linear residuals. Different segment clocks on
// each side ensure the second set cannot inherit the first one's NAVI.
inline Bytes layer(unsigned channels, unsigned first, unsigned frame, unsigned precision,
                   bool single = false, Packing packing = {}) {
    const bool second = first != 0;
    const unsigned segment = second ? 256 : 128;
    auto widths = packing.low;
    if (packing.reduction)
        for (auto& w : std::span(widths).first(channels)) w = w - packing.reduction + 1;
    const auto low_bits = std::accumulate(widths.begin(), widths.begin() + channels, 0u);
    const bool scalable = second || low_bits;
    const unsigned width = low_bits ? 12 : (second || channels == 5 ? 11 : 10);
    const unsigned extra = scalable ? width + 8 * channels : 0;
    const unsigned header = (35 + channels * 7 + extra + 7) / 8 + 2;
    Bits set;
    set.put(10, header - 1); set.put(4, channels - 1); set.put(channels, (1u << channels) - 1);
    set.put(5, precision - 1); set.put(5, 23); set.put(4, 12);
    set.put(7, 0); set.put(6 * channels, 0); // No pairwise or prediction.
    if (scalable) {
        set.put(width, segment * low_bits / 8);
        for (unsigned c = 0; c < channels; ++c) set.put(4, widths[c]);
        for (unsigned c = 0; c < channels; ++c) set.put(4, packing.reduction);
    }
    set.crc();
    Bits navi;
    Bytes payload;
    for (unsigned start = 0; start < 512; start += segment) {
        Bits coded, low;
        if (start == 0) {
            coded.put(2, 2); coded.put(5, 0); coded.put(5, 13);
        } else coded.put(1, 1);
        for (unsigned c = 0; c < channels; ++c)
            for (unsigned t = start; t < start + segment; ++t) {
                const auto source = sample(first + c, t, frame);
                const auto v = source >> packing.low[c];
                coded.put(14, static_cast<unsigned>(v < 0 ? -2 * v - 1 : 2 * v));
                const auto remainder = static_cast<unsigned>(source) & ((1u << packing.low[c]) - 1);
                const auto bias = source < 0 ? (1u << packing.reduction) - 1 : 0u;
                low.put(widths[c], (remainder + bias) >> packing.reduction);
            }
        if (packing.crc) coded.crc();
        if (packing.crc >= 2 && low_bits) low.crc();
        append(coded.data, low.data);
        navi.put(width, static_cast<unsigned>(coded.data.size()) - 1);
        append(payload, coded.data);
    }
    navi.crc();
    const unsigned length = scalable ? 14 : 13;
    const unsigned size_width = width + 2;
    const auto size = (length + set.data.size() + navi.data.size() + payload.size() + 3) & ~std::size_t{3};
    Bits common;
    common.put(8, single ? 1 : second ? 2 : 3); common.put(32, 0x34388c4f);
    common.put(4, 0); common.put(8, length - 1); common.put(5, size_width - 1);
    common.put(size_width, static_cast<unsigned>(size) - 1); common.put(4, 0);
    common.put(4, static_cast<unsigned>(std::countr_zero(512 / segment)));
    common.put(4, static_cast<unsigned>(std::countr_zero(segment)));
    common.put(5, width - 1); common.put(2, packing.crc); common.put(1, scalable);
    common.put(5, second ? 24 : channels - 1);
    if (scalable) common.put(4, packing.fixed);
    common.crc(5);
    append(common.data, set.data);
    append(common.data, navi.data);
    append(common.data, payload);
    common.data.resize(1 + size);
    return common.data;
}

inline Bytes waveforms(Bytes data, unsigned count, unsigned frame, bool single = false,
                       Packing objects = {}, Packing heights = {}) {
    const unsigned bits = count == 2 ? 20 : 24;
    append(data, layer(count, 0, frame, bits, single, objects));
    if (!single) append(data, layer(4, count, frame, bits, false, heights));
    while (data.size() % 4) data.push_back(0);
    return data;
}

inline Bytes tail(unsigned count, unsigned frame, unsigned centre = 58,
                  Mapping mapping = Mapping::rows, unsigned options = 32) {
    return waveforms(metadata(count, frame, centre, mapping, options), count, frame,
                     mapping == Mapping::five_one);
}

template <class Signal = decltype(&dts_fixture::sample)>
inline Bytes packet(const Bytes& extension, bool residual = false, Signal bed = dts_fixture::sample,
                    bool small = false, bool static_fields = true) {
    Bytes body;
    if (small) append_sets(body, {{6, 0, 0x3f, residual}}, 24, false, {}, bed);
    else append_sets(body, {{6, 0, 0x627, residual}, {2, 6, 0x180}}, 24, false, {}, bed);
    while ((14 + body.size()) % 4) body.push_back(0);
    append(body, extension);
    Bits header;
    header.put(32, 0x41a29547); header.put(4, 0); header.put(8, 13); header.put(5, 15);
    header.put(16, 13 + static_cast<unsigned>(body.size()));
    header.put(4, !small); header.put(4, 1); header.put(4, 8);
    header.put(5, 15); header.put(3, 0); header.put(5, 10); header.crc(4);
    append(header.data, body);
    auto au = core(192, true);
    append(au, wrap_xll(header.data, small ? 6 : 8, 24, true, true, 512, static_fields));
    return au;
}

inline Bytes stream(unsigned count, Mapping mapping = Mapping::rows) {
    Bytes data;
    for (unsigned i : {0u, 1u})
        append(data, packet(tail(count, i, 58, mapping), false, dts_fixture::sample, mapping == Mapping::five_one));
    return data;
}

} // namespace dts_fixture::mode1
