// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

#include <bit>
#include <cstddef>

namespace dts_fixture::pbr {

using View = std::span<const std::uint8_t>;

// Source fixtures use a BE16 Core followed by one XLL-only ExSS asset,
// or the same ExSS by itself. Read their lengths independently of libooa.
inline View carrier(const Bytes& au) {
    if (au.at(0) == 0x64) return {};
    const auto bytes = 1u + ((au.at(5) & 3u) << 12 | au.at(6) << 4 | au.at(7) >> 4);
    const auto aligned = (bytes + 3) & ~3u;
    if (aligned > au.size()) throw std::invalid_argument("short Core fixture");
    return View(au).first(aligned);
}

inline View payload(const Bytes& au) {
    const auto start = carrier(au).size();
    const auto word = unsigned{au.at(start + 5)} << 8 | au.at(start + 6);
    const auto bytes = 1u + (word & 0x2000 ? (word >> 1) & 0xfff : (word >> 5) & 0xff);
    if (start + bytes > au.size()) throw std::invalid_argument("short ExSS fixture");
    return View(au).subspan(start + bytes);
}

struct Header {
    unsigned channels{8}, bits{24};
    bool static_fields{true}, sync{true};
    unsigned delay{}, offset{}, id{}, buffer_kib{64}, rate_code{12}, reference_clock{2};
};

// TS 102 114 Tables 7-1 and 7-7. The signalled first sync can follow
// bytes belonging to a previously buffered XLL frame.
inline Bytes packet(View core, View data, Header h = {}) {
    constexpr unsigned header = 40, descriptor = 20;
    if (data.empty() || data.size() > (1u << 20) - header)
        throw std::invalid_argument("XLL fixture payload size");
    const auto n = static_cast<unsigned>(data.size());
    const bool large = n + header > (1u << 16);
    const unsigned width = large ? 20 : 16;
    Bits b;
    b.put(32, 0x64582025); b.put(10, 0); b.put(1, large);
    b.put(large ? 12 : 8, header - 1); b.put(width, n + header - 1);
    b.put(1, h.static_fields);
    if (h.static_fields) {
        b.put(2, h.reference_clock); b.put(3, 0); b.put(7, 0); // 512 reference ticks.
        b.put(1, 1); b.put(8, 1); b.put(1, 0);
    }
    b.put(width, n - 1);
    const auto end = b.count + 8 * descriptor;
    b.put(9, descriptor - 1); b.put(3, 0);
    if (h.static_fields) {
        b.put(3, 0); b.put(5, h.bits - 1); b.put(4, h.rate_code); b.put(8, h.channels - 1);
        b.put(1, 1);
        if (h.channels > 2) b.put(1, 0);
        if (h.channels > 6) b.put(1, 0);
        b.put(1, 1); b.put(2, 2); b.put(12, bed_masks(h.channels).groups);
        b.put(3, 0);
    }
    b.put(2, 0); b.put(2, core.empty() ? 1 : 0);
    if (!core.empty()) {
        const auto extension = core[10] & 0xf0;
        b.put(12, extension == 0x10 ? 0x209 : extension == 0x50 ? 0x205 : 0x201);
    }
    b.put(width, n - 1); b.put(1, h.sync);
    if (h.sync) {
        const auto delay_bits = std::bit_width(h.delay | 1u);
        b.put(4, h.buffer_kib / 16); b.put(5, delay_bits - 1);
        b.put(delay_bits, h.delay); b.put(width, h.offset);
    }
    b.put(3, h.id);
    while (b.count < end) b.put(1, 0);
    b.put(1, !core.empty()); // Backward-compatible Core, substream 0 and asset 0.
    b.data.resize(header - 2);
    b.crc(5);
    Bytes result(core.begin(), core.end());
    result.insert(result.end(), b.data.begin(), b.data.end());
    result.insert(result.end(), data.begin(), data.end());
    return result;
}

// AU 0 primes XLL. AU i completes XLL i against Core i, then starts
// XLL i+1. The last AU carries only a continuation, without another sync.
inline std::vector<Bytes> split(std::span<const Bytes> ordinary, unsigned channels = 8,
                                std::size_t prefix = 0, unsigned rate_code = 12, unsigned reference_clock = 2) {
    std::vector<Bytes> packets;
    View tail;
    for (std::size_t i = 0; i < ordinary.size(); ++i) {
        Bytes data(tail.begin(), tail.end());
        const bool sync = i + 1 < ordinary.size();
        const auto offset = static_cast<unsigned>(data.size());
        if (sync) {
            const auto next = payload(ordinary[i + 1]);
            const auto count = prefix ? prefix : next.size() / 8 * 4;
            if (count < 4 || count >= next.size()) throw std::invalid_argument("XLL fixture split point");
            data.insert(data.end(), next.begin(), next.begin() + count);
            tail = next.subspan(count);
        }
        packets.push_back(packet(carrier(ordinary[i]), data, {.channels = channels, .static_fields = i == 0,
                                 .sync = sync, .delay = 1, .offset = offset, .rate_code = rate_code,
                                 .reference_clock = reference_clock}));
    }
    return packets;
}

} // namespace dts_fixture::pbr
