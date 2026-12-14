// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fixtures/dts_audio.hpp"

#include <array>
#include <stdexcept>
#include <utility>

namespace uhd_fixture {

using dts_fixture::Bits;
using dts_fixture::Bytes;

struct Audio {
    unsigned index, id;
    Bytes bytes;
    bool send_id{true};
};

inline void variable(Bits& bits, unsigned value, std::array<unsigned, 4> widths = {2, 4, 6, 8}) {
    for (unsigned i = 0; i < widths.size(); ++i) {
        const unsigned capacity = 1U << widths[i];
        if (value < capacity) {
            if (i != 3) bits.put(1, 0);
            bits.put(widths[i], value);
            return;
        }
        bits.put(1, 1);
        value -= capacity;
    }
    throw std::runtime_error("UHD fixture field exceeds capacity");
}

// General mix, version 2.0, a single selectable presentation (default 48 kHz).
// Pass raw metadata starting at the chunk ID; optional CRCs are appended here.
inline Bytes frame(bool sync, std::vector<Bytes> metadata, const std::vector<Audio>& audio,
                   bool md_crc = false, unsigned ticks = 512,
                   unsigned clock_code = 2, unsigned rate_shift = 0) {
    if (md_crc) {
        for (auto& md : metadata) {
            Bits buf{std::move(md)};
            buf.crc();
            md = std::move(buf.data);
        }
    }
    const auto header = [&](unsigned size) {
        Bits b;
        b.put(32, sync ? 0x40411bf2 : 0x71c442e8);
        variable(b, size - 1, {5, 8, 10, 12});
        if (sync) {
            b.put(1, 0); b.put(1, 1); b.put(6, 0); // General mix, short version.
            b.put(2, 0); b.put(3, ticks / 512 - 1); b.put(2, clock_code);
            b.put(1, 0); b.put(2, rate_shift); b.put(2, 0); // No time code or interactivity limits.
            b.put(2, 1); // One presentation, selectable.
        }
        variable(b, static_cast<unsigned>(metadata.size()));
        for (const auto& md : metadata) {
            variable(b, static_cast<unsigned>(md.size()), {6, 9, 12, 15});
            b.put(1, md_crc);
        }
        variable(b, static_cast<unsigned>(audio.size()));
        for (const auto& chunk : audio) {
            variable(b, chunk.index);
            if (!sync) b.put(1, chunk.send_id);
            if (sync || chunk.send_id) variable(b, chunk.id);
            if (chunk.id) variable(b, static_cast<unsigned>(chunk.bytes.size()), {9, 11, 13, 16});
        }
        if (sync) b.put(1, 0); // No peak bit rate smoothing.
        b.crc();
        return b.data;
    };
    // The FTOC length code grows as the directory crosses a tier boundary.
    unsigned size = 1;
    auto bytes = header(size);
    while (bytes.size() != size) {
        size = static_cast<unsigned>(bytes.size());
        bytes = header(size);
    }
    for (const auto& md : metadata) bytes.insert(bytes.end(), md.begin(), md.end());
    for (const auto& ac : audio) bytes.insert(bytes.end(), ac.bytes.begin(), ac.bytes.end());
    return bytes;
}

} // namespace uhd_fixture
