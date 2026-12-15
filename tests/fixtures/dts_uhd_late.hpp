// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture {

// TS 103 491 Tables 7-5, 7-16 and 7-21. Object 21 and group 224 join
// AP1 after a sync and a predictive AU, disappear at AU 4 and return at
// AU 5. Their AP's gain table is transmitted only at sync.
inline Bytes late_presentations() {
    using namespace group_data;
    const std::vector<uhd_fixture::Presentation> aps(3);
    Bytes stream;
    for (unsigned au = 0; au < 6; ++au) {
        const bool sync = au == 0;
        auto base = header(sync, {7});
        if (sync) source(base, 0, {120}, 60, false);
        else base.put(5, 0b11000);

        const auto chunk = [](unsigned ap, std::initializer_list<unsigned> ids) {
            Bits md;
            md.put(8, 1);
            uhd_fixture::variable(md, ap, {0, 2, 4, 4});
            uhd_fixture::variable(md, static_cast<unsigned>(ids.size() - 1), {3, 4, 6, 8});
            for (auto value : ids) id(md, value);
            return md;
        };
        auto part = sync ? chunk(1, {11, 12}) :
                    au == 1 || au == 4 ? chunk(1, {11}) : chunk(1, {11, 21, 224});
        if (sync) {
            part.put(1, 1); part.put(5, 19); part.put(5, 0); // 11-channel scale only.
            source(part, 1, {100}, 60, false, false, 22); // Dynamic FL, lambda 0.9978.
            source(part, 0, {120}, 60, true, false);      // Static centre.
        } else if (au == 1 || au == 4) {
            // Move 11 while neither requested ID is present. On the next
            // AU it inherits both this position and the updated gain.
            part.put(4, 0b1011); part.put(6, au == 1 ? 54 : 60);
            part.put(1, 1); part.put(8, au == 1 ? 140 : 100); part.put(2, 0);
        } else {
            part.put(5, 0b10000); // Hold 11.
            if (au == 3) {
                part.put(5, 0b11000); // Hold 21.
                part.put(3, 0b101); part.put(2, 2); // Group now enables 12.
            } else {
                if (au == 2) source(part, 0, {193}, 60, false); // 21: SR on waveform 0.
                else source(part, 1, {120}, 54, false);         // Re-enter as C on waveform 1.
                part.put(2, 1); // Dynamic, active group.
                members(part, {11, 12}, au == 2 ? 1 : 3);
            }
            part.put(1, 0); // No group extension.
        }

        // AP2 signals the reference studio at sync (§7.8.3). The five
        // predictive AUs inherit it for selections that include AP2.
        auto studio = chunk(2, {9});
        if (sync) {
            studio.put(5, 0); studio.put(1, 1);
            studio.put(4, 5); studio.put(4, 2); studio.put(3, 1); // 8 m, 50°, scope.
            source(studio, 1, {100}, 60, false);
        } else studio.put(5, 0b11000);

        auto [common, set] = xll(512, au * 512);
        const auto packet = uhd_fixture::frame(sync,
            {std::move(base.data), std::move(part.data), std::move(studio.data)},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 512, 2, 0, aps, true);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
