// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_object_stream.hpp"

namespace dts_uhd_fixture {
namespace group_data {

// TS 103 491 §§6.3.4 and 7.8.8 use the same ID coding for the object
// directory and each group's reference list.
inline void id(Bits& md, unsigned value) {
    md.put(1, value > 15);
    md.put(value > 15 ? 8 : 4, value);
}

inline Bits header(bool sync, std::initializer_list<unsigned> ids) {
    Bits md;
    md.put(8, 1); md.put(1, 0); // Presentation 0.
    uhd_fixture::variable(md, static_cast<unsigned>(ids.size() - 1), {3, 4, 6, 8});
    for (auto value : ids) id(md, value);
    if (sync) md.put(6, 0); // No mix scales, distributed or studio metadata.
    return md;
}

// Type 6 single point or type 7 triplet referencing one XLL channel.
inline void source(Bits& md, unsigned waveform, std::initializer_list<unsigned> azimuths,
                   unsigned gain = 60, bool fixed = true, bool active = true, unsigned smoothing = 0,
                   unsigned elevation = 60) {
    const bool triplet = azimuths.size() == 3;
    md.put(1, 1); md.put(1, fixed); md.put(1, active);
    md.put(3, triplet ? 7 : 6); md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8}); // Chunk 3.
    md.put(4, waveform); md.put(2, 0); // Short index, no loudness or interactivity.
    if (!triplet) md.put(2, 0); // One waveform.
    md.put(2, 0); // Basic renderer.
    md.put(2, 3); md.put(6, gain);
    if (triplet) uhd_fixture::variable(md, 2, {2, 3, 4, 5});
    unsigned index = 0;
    for (auto azimuth : azimuths) {
        if (triplet) md.put(2, index++);
        md.put(2, 1); md.put(8, azimuth);
        if (elevation == 60) md.put(1, 0);
        else { md.put(2, 3); md.put(7, elevation); }
    }
    md.put(2, 3); md.put(5, smoothing); md.put(1, 0); // Explicit lambda, no extension.
}

// Table 7-21. New groups and membership updates always carry a mask.
inline void members(Bits& md, std::initializer_list<unsigned> ids, unsigned mask) {
    uhd_fixture::variable(md, static_cast<unsigned>(ids.size() - 1), {1, 3, 3, 4});
    for (auto value : ids) id(md, value);
    md.put(static_cast<unsigned>(ids.size()), mask);
}

inline Bytes access_unit(Bytes md, unsigned index) {
    const bool sync = index == 0;
    const unsigned ftoc = sync ? 18 : 13;
    while ((ftoc + md.size() + 2) % 4) md.push_back(0); // XLL alignment after CRC.
    auto [common, set] = xll(512, index * 512);
    return uhd_fixture::frame(sync, {std::move(md)},
        {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true);
}

} // namespace group_data

// Four 512-sample AUs at 48 kHz. Group 255 enables child 224. Its mask
// switches waveform 1 from FL to FR to silence. The final membership
// update restores FR and mutes the centre on waveform 0.
inline Bytes groups() {
    using namespace group_data;
    auto first = header(true, {7, 11, 15, 224, 255});
    source(first, 1, {100}, 60, true, false); // 7: FL, inactive before masking.
    source(first, 1, {140}, 54);              // 11: FR, gain 23170/32768.
    source(first, 0, {120});                  // 15: centre.
    first.put(2, 0); // Dynamic group 224, inactive before masking.
    members(first, {7, 11}, 1);
    first.put(1, 1); // 37-bit group extension precedes the parent.
    uhd_fixture::variable(first, 36, {5, 7, 9, 11});
    first.put(32, 0xa1428ea7); first.put(5, 0x15);
    first.put(2, 3); // Static, active parent 255.
    members(first, {224}, 1);
    first.put(1, 0);
    auto bytes = access_unit(std::move(first.data), 0);
    for (unsigned i = 1; i < 4; ++i) {
        auto update = header(false, {224});
        if (i < 3) {
            update.put(3, 0b001); // Inactive, same members, new mask.
            update.put(2, i == 1 ? 2 : 0);
        } else {
            update.put(2, 0b01); // Inactive, replace membership.
            members(update, {11, 7, 15}, 1);
        }
        update.put(1, 0);
        const auto next = access_unit(std::move(update.data), i);
        bytes.insert(bytes.end(), next.begin(), next.end());
    }
    return bytes;
}

// Three 512-sample AUs at 48 kHz. Static group 224 enables both dynamic
// objects on waveform 1. The independent centre stays on waveform 0.
inline Bytes shared() {
    using namespace group_data;
    auto first = header(true, {7, 11, 15, 224});
    source(first, 1, {100}, 60, false, false, 22); // FL, unity, lambda 0.9978.
    source(first, 1, {140}, 54, false, false, 31); // FR, 23170/32768, lambda 0.9999.
    source(first, 0, {120});
    first.put(2, 3); members(first, {7, 11}, 3); first.put(1, 0);
    auto bytes = access_unit(std::move(first.data), 0);

    auto change = header(false, {11, 7});
    change.put(4, 0b1111); change.put(6, 60); // 11: unity, move to FL.
    change.put(1, 1); change.put(8, 100); change.put(2, 0);
    change.put(4, 0b1111); change.put(6, 48); // 7: 16423/32768, hold FL.
    change.put(3, 0); // Hold azimuth and lambda, no extension.
    const auto next = access_unit(std::move(change.data), 1);
    bytes.insert(bytes.end(), next.begin(), next.end());

    auto hold = header(false, {7, 11});
    hold.put(5, 0b11000); hold.put(5, 0b11000); // Keep both targets and lambdas.
    const auto last = access_unit(std::move(hold.data), 2);
    bytes.insert(bytes.end(), last.begin(), last.end());
    return bytes;
}

} // namespace dts_uhd_fixture
