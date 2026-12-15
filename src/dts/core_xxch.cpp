// SPDX-License-Identifier: Apache-2.0
#include "core_xxch.hpp"
#include "core_subbands.hpp"
#include "crc.hpp"
#include "hd_gain.hpp"
#include "xll_bed.hpp"

#include <cmath>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using core::Fields;

// Tables 6-22/23. In a 7.1 presentation the compatible Ls/Rs feeds
// carry Lss/Rss. Each rear channel can contribute to any Core feed.
constexpr unsigned core_mask = 0x627;
constexpr unsigned destinations[]{0x001, 0x002, 0x004, 0x020, 0x200, 0x400};

void read_mix(Fields& bits, unsigned width, XxchMix& mix) {
    mix.embedded = bits.read(1);
    const auto scale = bits.read(6);
    if (scale < 11 || scale > 61) throw "invalid_dts_xxch_scale"sv;
    // The six-bit magnitude selects every fourth row of D.11. Scaling
    // spans -40 to 0 dB and coefficient zero denotes silence.
    mix.inverse = static_cast<std::int32_t>(std::lround(65536 / downmix_magnitude(4 * (scale - 1))));
    const unsigned masks[]{bits.read(width), bits.read(width)};
    for (unsigned src = 0; src < 2; ++src) {
        if (masks[src] & ~core_mask) throw "invalid_dts_xxch_destination"sv;
        for (unsigned dest = 0; dest < std::size(destinations); ++dest) {
            if (!(masks[src] & destinations[dest])) continue;
            const auto code = bits.read(7);
            const auto level = code & 63;
            if (!level) continue;
            if (level > 61) throw "invalid_dts_xxch_coefficient"sv;
            const auto magnitude = std::llround(32768 * downmix_magnitude(4 * (level - 1)));
            const auto signed_gain = code & 64 ? magnitude : -magnitude;
            mix.weight[dest][src] = static_cast<std::int32_t>((mix.inverse * signed_gain + 32768) >> 16);
        }
    }
}
} // namespace

// TS 102 114 Tables 6-21 and 6-23. The frame and set headers have
// separate extents. Reserved header bits precede each checksum.
XxchSet read_xxch(std::span<const std::uint8_t> data, XxchMix& mix) {
    Fields header{BitReader(data)};
    if (header.read(32) != 0x47004a03) throw "invalid_dts_xxch_sync"sv;
    const auto size = header.read(6) + 1;
    const bool crc = header.read(1);
    const auto width = header.read(5) + 1;
    if (header.read(2) || width < 11) throw "unsupported_dts_xxch_layout"sv;
    const auto count = header.read(14) + 1;
    if (size * 8 < header.bits.position() + width + 16 || size > data.size() ||
        !valid_crc(data.subspan(4, size - 4))) throw "invalid_dts_xxch_header"sv;
    if (header.read(width) != core_mask) throw "unsupported_dts_xxch_core_layout"sv;
    if (count > data.size() - size) throw "invalid_dts_xxch_set_size"sv;

    const auto set = data.subspan(size, count);
    const auto bytes = (set.front() >> 1) + 1u;
    if (bytes >= count || (crc && (bytes <= 2 || !valid_crc(set.first(bytes)))))
        throw "invalid_dts_xxch_set_header"sv;
    Fields bits{BitReader(set.first(bytes - (crc ? 2 : 0)))};
    bits.read(7); // nuXXChChSetHeaderSize
    if (bits.read(3) != 1 || (bits.read(width - 6) << 6) != 0x180)
        throw "unsupported_dts_xxch_rear_layout"sv;
    if (bits.read(1)) read_mix(bits, width, mix);
    return {bits.bits, set.subspan(bytes)};
}

void restore_xxch(std::span<CorePlane> planes, const XxchMix& mix) {
    if (!mix.embedded) return;
    // Table 6-22 places the LFE bit before the side pair. The Core
    // synthesizer supplies LFE after the seven full-band signals.
    constexpr unsigned order[]{0, 1, 2, 7, 3, 4};
    for (unsigned dest = 0; dest < std::size(order); ++dest) {
        auto& pcm = planes[order[dest]].samples;
        for (std::size_t i = 0; i < pcm.size(); ++i) {
            auto value = (std::int64_t{pcm[i]} * mix.inverse + 32768) >> 16;
            for (unsigned src = 0; src < 2; ++src) {
                const auto rear = planes[5 + src].samples[i];
                value -= (std::int64_t{rear} * mix.weight[dest][src] + 16384) >> 15;
            }
            pcm[i] = core::clip(value);
        }
    }
}

} // namespace ooa::dts
