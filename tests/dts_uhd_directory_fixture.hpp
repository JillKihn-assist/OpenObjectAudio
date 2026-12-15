// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fixtures/dts_audio.hpp"

#include <array>
#include <optional>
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

// TS 103 491 Table 6-26. The directory still declares the logical
// audio sizes for this AU. The physical payload can cross AU boundaries.
struct Pbr {
    Bytes payload;
    std::optional<unsigned> sync_offset_bytes{};
    unsigned delay_frames{}, buffer_kib{128};
};

inline void write_pbr(Bits& bits, const Pbr& pbr) {
    unsigned width = 9;
    while (width < 18 && pbr.payload.size() > (1u << width)) width += 3;
    bits.put(2, (width - 9) / 3);
    bits.put(width, static_cast<unsigned>(pbr.payload.size() - 1));
    bits.put(1, pbr.sync_offset_bytes.has_value());
    if (pbr.sync_offset_bytes) {
        bits.put(2, pbr.buffer_kib / 64 - 1);
        bits.put(8, pbr.delay_frames);
        bits.put(width - 2, *pbr.sync_offset_bytes / 4);
    }
}

inline void variable(Bits& bits, unsigned value, std::array<unsigned, 4> widths = {2, 4, 6, 8}) {
    for (unsigned i = 0; i < widths.size(); ++i) {
        const auto capacity = std::uint64_t{1} << widths[i];
        if (value < capacity) {
            if (i != 3) bits.put(1, 0);
            bits.put(widths[i], value);
            return;
        }
        bits.put(1, 1);
        value -= static_cast<unsigned>(capacity);
    }
    throw std::runtime_error("UHD fixture field exceeds capacity");
}

struct Presentation {
    bool selectable{true};
    std::uint32_t dependencies{}, explicit_lists{};
    std::array<std::uint32_t, 32> object_masks{};
    std::uint32_t updates{}; // Predictive frame only.
};

inline void write_presentations(Bits& b, bool sync, const std::vector<Presentation>& presentations) {
    if (presentations.empty() || presentations.size() > 32)
        throw std::runtime_error("invalid presentation count");
    if (sync) variable(b, static_cast<unsigned>(presentations.size() - 1), {0, 2, 4, 5});
    for (unsigned i = 0; i < presentations.size(); ++i) {
        const auto& p = presentations[i];
        if (sync) b.put(1, p.selectable);
        if (!p.selectable) continue;
        if (sync) {
            b.put(i, p.dependencies);
            for (unsigned k = 0; k < i; ++k)
                if (p.dependencies & (1u << k)) b.put(1, (p.explicit_lists >> k) & 1u);
        }
        for (unsigned k = 0; k < i; ++k) {
            if (!(p.explicit_lists & (1u << k))) continue;
            const bool update = p.updates & (1u << k);
            if (!sync) b.put(1, update);
            if (sync || update) variable(b, p.object_masks[k], {4, 8, 16, 32});
        }
    }
}

// General mix, version 2.0, defaulting to one selectable presentation at 48 kHz.
// Pass raw metadata starting at the chunk ID; optional CRCs are appended here.
inline Bytes frame(bool sync, std::vector<Bytes> metadata, const std::vector<Audio>& audio,
                   bool md_crc = false, unsigned ticks = 512,
                   unsigned clock_code = 2, unsigned rate_shift = 0,
                   const std::vector<Presentation>& presentations = {Presentation{}}, bool align_audio = false,
                   bool interactive_limits = false, std::optional<Pbr> pbr = {}) {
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
            b.put(1, 0); b.put(2, rate_shift); // No time code.
            b.put(1, 0); b.put(1, interactive_limits);
        }
        write_presentations(b, sync, presentations);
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
        if (sync) b.put(1, pbr.has_value());
        if (pbr) write_pbr(b, *pbr);
        if (align_audio) {
            std::size_t following = 2; // FTOC CRC and metadata precede the first audio chunk.
            for (const auto& md : metadata) following += md.size();
            while ((b.data.size() + following) % 4) b.data.push_back(0);
        }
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
    if (pbr) {
        while (bytes.size() % 4) bytes.push_back(0); // §6.4.16.7.
        bytes.insert(bytes.end(), pbr->payload.begin(), pbr->payload.end());
    } else {
        for (const auto& ac : audio) bytes.insert(bytes.end(), ac.bytes.begin(), ac.bytes.end());
    }
    return bytes;
}

} // namespace uhd_fixture
