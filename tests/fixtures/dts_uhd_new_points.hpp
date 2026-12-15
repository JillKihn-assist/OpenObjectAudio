// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture {

enum class NewPoint { defaults, start };

// TS 103 491 Tables 7-32 and 7-34. Four 1,024-sample AUs at 48 kHz.
// The two streams differ in how a previously unseen index obtains its
// position parameters. Both use only counts with unambiguous index widths.
inline Bytes new_points(NewPoint policy) {
    const auto positions = [policy](Bits& b, std::initializer_list<unsigned> order,
                                    unsigned registered, bool mirror = false) {
        constexpr unsigned azimuth[]{100, 120, 140, 47, 193, 100, 140}; // FL C FR SL SR FL FR
        if (registered) b.put(2, 2); // Update sources, retain object gain.
        uhd_fixture::variable(b, static_cast<unsigned>(order.size() - 1), {2, 3, 4, 5});
        for (unsigned slot : order) {
            b.put(order.size() == 3 ? 2 : 3, slot);
            if (slot >= 3 && policy == NewPoint::defaults) continue; // No position fields.
            if (slot >= registered) {
                if (slot == 4) b.put(2, 2); // Radius present, preset unity.
                else b.put(1, 0);
                b.put(1, 1); b.put(8, azimuth[slot]);
                b.put(1, 0);
            } else {
                if (slot == 4) b.put(1, 0); // Hold radius.
                b.put(1, mirror);
                if (mirror) b.put(8, 240 - azimuth[slot]);
            }
        }
    };
    Bytes stream;
    for (unsigned au = 0; au < 4; ++au) {
        const bool sync = au == 0;
        auto md = sync ? group_data::header(true, {7, 11}) : group_data::header(false, {7});
        if (sync) {
            md.put(3, 0b101); // Active dynamic object 7, type 7, waveform 1.
            md.put(3, 7); md.put(3, 7); md.put(1, 0);
            uhd_fixture::variable(md, 3, {1, 4, 4, 8});
            md.put(4, 1); md.put(4, 0);
            md.put(2, 3); md.put(6, 54);
            positions(md, {2, 0, 1}, 0);
            positions(md, {4, 1, 3, 0, 2}, 3);
            md.put(2, 3); md.put(5, 22); md.put(1, 0);

            md.put(3, 0b110); // Inactive static object 11 binds waveform 0.
            md.put(3, 6); md.put(3, 7); md.put(1, 0);
            uhd_fixture::variable(md, 3, {1, 4, 4, 8});
            md.put(10, 0); md.put(5, 0); // Default gain and centre, then hold.
            md.put(2, 3); md.put(5, 0); md.put(1, 0);
        } else {
            md.put(2, 3); // Object 7 stays active.
            if (au == 1) {
                md.put(1, 0); // Hold five, then add slots 6 and 5.
                positions(md, {6, 2, 5, 3, 1, 4, 0}, 5);
            } else {
                if (au == 2) positions(md, {3, 0, 2}, 7);
                else positions(md, {5, 1, 4, 6, 2, 0, 3}, 7, true);
                md.put(1, 0);
            }
            md.put(2, 0); // Retain lambda, no extension.
        }
        auto [common, set] = xll(1024, au * 1024);
        const auto packet = uhd_fixture::frame(sync, {std::move(md.data)},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
