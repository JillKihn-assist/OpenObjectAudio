// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture {

enum class MultipointCase { normal, duplicate_index, invalid_index, changed_count, missing_flags };

// Table 7-32. Both readings of the 18-bit position field end at lambda.
// One-bit indices place slot 1 at -78° elevation, two-bit indices place
// slot 0 at -27° azimuth. The other point stays at the centre in each case.
inline void ambiguous_source(Bits& first) {
    first.put(3, 0b101); // Dynamic, active.
    first.put(3, 7); first.put(3, 7); first.put(1, 0);
    uhd_fixture::variable(first, 3, {1, 4, 4, 8});
    first.put(4, 1); first.put(4, 0); // Waveform 1, basic renderer.
    first.put(1, 0); // Unity gain.
    uhd_fixture::variable(first, 1, {2, 3, 4, 5});
    first.put(18, 0b000101100110001000);
    first.put(2, 3); first.put(5, 22); first.put(1, 0);
}

inline Bytes index_ambiguous() {
    auto first = group_data::header(true, {7, 11});
    ambiguous_source(first);
    group_data::source(first, 0, {140}); // Static object 11 at +30°.

    auto hold = group_data::header(false, {7});
    hold.put(5, 0b11000); // Inherit both points and lambda.
    auto one = group_data::header(false, {7});
    one.put(3, 0b111);
    uhd_fixture::variable(one, 0, {2, 3, 4, 5}); // Only slot 0 remains active.
    // Zero or one index bit, hold the angle and lambda, no extension.
    one.put(4, 0);
    auto bytes = group_data::access_unit(std::move(first.data), 0);
    unsigned index = 1;
    for (auto* md : {&hold, &one}) {
        const auto au = group_data::access_unit(std::move(md->data), index++);
        bytes.insert(bytes.end(), au.begin(), au.end());
    }
    return bytes;
}

// TS 103 491 Tables 7-22, 7-32 and 7-34. Each frame covers 512 samples at
// 48 kHz. Object 7 shares waveform 1 among three points. Object 11 uses
// waveform 0 at the centre, coincident with source 1 of object 7.
inline Bytes multipoint(MultipointCase variant = MultipointCase::normal) {
    Bits first;
    first.put(8, 1); first.put(1, 0); first.put(4, 1);
    first.put(5, 7); first.put(5, 11);
    first.put(6, 0); // Presentation 0, no scales, distributed or studio metadata.

    const auto object = [&](unsigned type, unsigned waveform, unsigned gain) {
        first.put(3, 0b101); // All renderers, dynamic, active.
        first.put(3, type); first.put(3, 7); first.put(1, 0);
        uhd_fixture::variable(first, 3, {1, 4, 4, 8});
        first.put(4, waveform);
        first.put(2, 0); // No loudness or interactivity.
        if (type == 6) first.put(2, 0); // Type 7 implies one waveform.
        first.put(2, 0); // Basic renderer configuration.
        first.put(2, 3); first.put(6, gain);
    };
    const auto point = [&](unsigned azimuth, bool radius_present = false) {
        first.put(1, radius_present);
        if (radius_present) first.put(1, 0); // Start at the unit sphere.
        first.put(1, 1); first.put(8, azimuth);
        first.put(1, 0); // Zero elevation.
    };
    object(7, 1, 54);
    uhd_fixture::variable(first, 2, {2, 3, 4, 5}); // Three source indices.
    first.put(2, 2); point(140);       // FR
    first.put(2, 1); point(120);       // C
    first.put(2, 0); point(100, true); // FL
    first.put(2, 3); first.put(5, 22); first.put(1, 0); // Lambda, no extension.
    object(6, 0, 60);
    point(120);
    first.put(2, 3); first.put(5, 0); first.put(1, 0);

    Bits next;
    next.put(8, 1); next.put(1, 0); next.put(4, 1);
    next.put(5, 11); next.put(5, 7);
    next.put(5, 0b11000); // Object 11 active, hold point and lambda, no extension.
    next.put(4, 0b1111); next.put(6, 48); // Object 7 active, update point and gain.
    const bool more = variant == MultipointCase::changed_count;
    uhd_fixture::variable(next, more ? 4 : 2, {2, 3, 4, 5});
    const unsigned width = more ? 3 : 2;
    next.put(width, 0); next.put(1, 1); next.put(6, 32); // Only source 0 has a radius update.
    next.put(1, 1); next.put(8, 47); // FL to SL.
    next.put(width, 2); next.put(1, 1); next.put(8, 193); // FR to SR.
    unsigned last = 1;
    if (variant == MultipointCase::duplicate_index) last = 2;
    if (variant == MultipointCase::invalid_index) last = 3;
    next.put(width, last);
    // The third index ends on a byte boundary, before its azimuth flag.
    if (variant != MultipointCase::missing_flags) {
        next.put(1, 0); // Centre holds its azimuth after changing slots.
        if (more) { next.put(width, 3); next.put(width, 4); }
        next.put(2, 0); // Hold lambda, no extension.
    }

    // Align each XLL header after the FTOC (18 or 13 bytes) and metadata CRC.
    while ((18 + first.data.size() + 2) % 4) first.data.push_back(0);
    while ((13 + next.data.size() + 2) % 4) next.data.push_back(0);
    auto [header, set] = xll();
    auto [next_header, next_set] = xll(512, 512);
    auto bytes = uhd_fixture::frame(true, {first.data},
        {{2, 0x40, std::move(header)}, {3, 0x41, std::move(set)}}, true);
    const auto update = uhd_fixture::frame(false, {next.data},
        {{2, 0x40, std::move(next_header), false}, {3, 0x41, std::move(next_set), false}}, true);
    bytes.insert(bytes.end(), update.begin(), update.end());
    return bytes;
}

} // namespace dts_uhd_fixture
