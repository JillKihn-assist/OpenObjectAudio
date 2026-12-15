// SPDX-License-Identifier: Apache-2.0
#include "core_xxch.hpp"
#include "core_subbands.hpp"
#include "crc.hpp"
#include "hd_gain.hpp"
#include "xll_bed.hpp"

#include <bit>
#include <cmath>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using core::Fields;

// Table 6-22. Read coefficients in speaker-mask order. Synthesis keeps
// Lss/Rss in the two Core surround slots even when Lsr and Rsr are split.
constexpr struct { unsigned bit, plane; } destinations[]{
    {0x001, 0}, {0x002, 1}, {0x004, 2}, {0x020, 7},
    {0x080, 5}, {0x100, 6}, {0x200, 3}, {0x400, 4}
};
constexpr unsigned rear_mask = 0x180;

void read_mix(Fields& bits, unsigned width, unsigned preceding, XxchMix& mix) {
    if (bits.read(1)) mix.targets = preceding;
    const auto scale = bits.read(6);
    if (scale < 11 || scale > 61) throw "invalid_dts_xxch_scale"sv;
    // The six-bit magnitude selects every fourth row of D.11. Scaling
    // spans -40 to 0 dB and coefficient zero denotes silence.
    mix.inverse = static_cast<std::int32_t>(std::lround(65536 / downmix_magnitude(4 * (scale - 1))));
    unsigned masks[2]{};
    for (unsigned src = 0; src < mix.count; ++src) {
        masks[src] = bits.read(width);
        if (masks[src] & ~preceding) throw "invalid_dts_xxch_destination"sv;
    }
    for (unsigned src = 0; src < mix.count; ++src) {
        for (const auto [bit, plane] : destinations) {
            if (!(masks[src] & bit)) continue;
            const auto code = bits.read(7);
            const auto level = code & 63;
            if (!level) continue;
            if (level > 61) throw "invalid_dts_xxch_coefficient"sv;
            const auto magnitude = std::llround(32768 * downmix_magnitude(4 * (level - 1)));
            const auto signed_gain = code & 64 ? magnitude : -magnitude;
            mix.weight[plane][src] = static_cast<std::int32_t>((mix.inverse * signed_gain + 32768) >> 16);
        }
    }
}
} // namespace

// TS 102 114 Tables 6-21 and 6-23. A channel set's declared length
// includes its header. Subsequent sets start at the declared end even
// when a preceding audio payload contains reserved bytes.
std::vector<XxchSet> read_xxch(std::span<const std::uint8_t> data, bool has_lfe) {
    Fields header{BitReader(data)};
    if (header.read(32) != 0x47004a03) throw "invalid_dts_xxch_sync"sv;
    const auto size = header.read(6) + 1;
    const bool crc = header.read(1);
    const auto width = header.read(5) + 1;
    const auto sets = header.read(2) + 1;
    if (sets > 2 || width < 11) throw "unsupported_dts_xxch_layout"sv;
    if (size * 8 < header.bits.position() + 14 * sets + width + 16 || size > data.size() ||
        !valid_crc(data.subspan(4, size - 4))) throw "invalid_dts_xxch_header"sv;
    unsigned sizes[2]{};
    for (unsigned i = 0; i < sets; ++i) sizes[i] = header.read(14) + 1;
    unsigned preceding = header.read(width);
    if (preceding != (has_lfe ? 0x627u : 0x607u)) throw "unsupported_dts_xxch_core_layout"sv;
    data = data.subspan(size);

    std::vector<XxchSet> result;
    result.reserve(sets);
    for (unsigned i = 0; i < sets; ++i) {
        if (sizes[i] > data.size()) throw "invalid_dts_xxch_set_size"sv;
        const auto set = data.first(sizes[i]);
        data = data.subspan(sizes[i]);
        const auto bytes = (set.front() >> 1) + 1u;
        if (bytes >= set.size() || (crc && (bytes <= 2 || !valid_crc(set.first(bytes)))))
            throw "invalid_dts_xxch_set_header"sv;
        Fields bits{BitReader(set.first(bytes - (crc ? 2 : 0)))};
        bits.read(7);
        const auto count = bits.read(3) + 1;
        const auto mask = bits.read(width - 6) << 6;
        if (mask & ~rear_mask) throw "unsupported_dts_xxch_rear_layout"sv;
        if ((mask & preceding) || std::popcount(mask) != static_cast<int>(count))
            throw "invalid_dts_xxch_set_layout"sv;
        XxchMix mix{.first = (mask & 0x80) ? 5u : 6u, .count = count};
        if (bits.read(1)) read_mix(bits, width, preceding, mix);
        result.push_back({mix, bits.bits, set.subspan(bytes)});
        preceding |= mask;
    }
    if ((preceding & rear_mask) != rear_mask) throw "unsupported_dts_xxch_rear_layout"sv;
    return result;
}

void restore_xxch(std::span<CorePlane> planes, const XxchMix& mix) {
    // Undo the fold into Core before restoring higher sets. The first
    // rear channel can itself still contain a later set's contribution.
    for (const auto [bit, dest] : destinations) {
        if (!(mix.targets & bit)) continue;
        auto& pcm = planes[dest].samples;
        for (std::size_t i = 0; i < pcm.size(); ++i) {
            auto value = (std::int64_t{pcm[i]} * mix.inverse + 32768) >> 16;
            for (unsigned src = 0; src < mix.count; ++src) {
                const auto rear = planes[mix.first + src].samples[i];
                value -= (std::int64_t{rear} * mix.weight[dest][src] + 16384) >> 15;
            }
            pcm[i] = core::clip(value);
        }
    }
}

} // namespace ooa::dts
