// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

#include <span>

namespace dts_uhd_fixture {

// TS 103 491 §§6.3.2, 6.4.14.2 and 7.8.11.24–26. Twenty-four static
// objects each carry 10,880 extension bits. Together with the definitions
// this exceeds a single 32,767-byte metadata chunk. The control stream
// omits only the extensions and packs each AU's objects in one chunk.
inline Bytes metadata_parts(bool split) {
    Bytes stream;
    for (unsigned au = 0; au < 4; ++au) {
        const bool sync = au == 0;
        std::vector<unsigned> ids;
        if (sync) {
            for (unsigned id = 16; id < 40; ++id) {
                ids.push_back(id);
                if (id == 27) ids.push_back(7);
            }
            ids.push_back(11);
        } else {
            // The two moving sources change chunks. ID 41 first appears
            // after sync. Static IDs 16..39 have no predictive payload.
            ids = {au == 2 ? 7u : 11u, 41, au == 2 ? 11u : 7u};
        }
        const auto chunk = [&](std::span<const unsigned> objects) {
            Bits md;
            md.put(8, 1); md.put(1, 0); // Lean objects, AP0.
            uhd_fixture::variable(md, static_cast<unsigned>(objects.size() - 1), {3, 4, 6, 8});
            for (auto id : objects) group_data::id(md, id);
            if (sync) md.put(6, 0);
            for (auto id : objects) {
                if (sync && id >= 16) {
                    md.put(3, 0b110); // Static, default silent.
                    md.put(3, 6); md.put(3, 7); md.put(1, 0);
                    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
                    md.put(10, 0); // Waveform 0, no optional metadata, basic renderer.
                    md.put(4, 0); // Unity at the centre.
                    md.put(2, 3); md.put(5, 0); md.put(1, split);
                    if (split) {
                        uhd_fixture::variable(md, 10880 - 1, {7, 9, 11, 13});
                        for (unsigned i = 0; i < 10880 / 8; ++i) md.put(8, (id + i) & 255u);
                    }
                } else if (sync) {
                    if (id == 7) group_data::source(md, 1, {100}, 60, false);
                    else group_data::source(md, 0, {140}, 54, false);
                } else if (id == 41) {
                    if (au == 1) group_data::source(md, 1, {120}, 60, false, false);
                    else md.put(5, 0b10000);
                } else if (au == 2) {
                    md.put(5, 0b11000); // Hold the surrounds.
                } else {
                    md.put(5, 0b11101); // Active, update azimuth only.
                    md.put(8, au == 1 ? (id == 7 ? 47 : 193) : (id == 7 ? 100 : 140));
                    md.put(2, 0);
                }
            }
            return md.data;
        };
        const std::span<const unsigned> all(ids);
        std::vector<Bytes> metadata;
        if (split) {
            metadata.push_back(chunk(all.first(all.size() / 2)));
            metadata.push_back(chunk(all.subspan(all.size() / 2)));
            if (sync && metadata[0].size() + metadata[1].size() <= 32767)
                throw std::logic_error("split metadata fits one chunk");
        } else {
            metadata.push_back(chunk(all));
        }
        auto [common, set] = xll(512, au * 512);
        const auto packet = uhd_fixture::frame(sync, std::move(metadata),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 512, 2, 0, {uhd_fixture::Presentation{}}, true);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
