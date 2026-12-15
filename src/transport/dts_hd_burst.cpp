// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_hd_burst.hpp>

#include <ooa/dts_access_unit.hpp>
#include "iec61937_internal.hpp"

#include <algorithm>
#include <utility>

namespace ooa {

Iec61937Result pack_iec61937_dts_hd(std::span<const std::uint8_t> au) {
    return DtsHdBurstPacker{}.push(au);
}

Iec61937Result DtsHdBurstPacker::push(std::span<const std::uint8_t> au) {
    const auto parsed = inspect_dts_access_unit(au, true);
    if (parsed.status == DtsProbeStatus::error) return {parsed.error, parsed.byte_offset};
    const auto& core = parsed.core;
    if (!parsed.has_core() || core.termination || core.sample_rate != 48000)
        return {"DTS-HD requires a normal 48 kHz big-endian 16-bit core"};
    if (parsed.consumed_bytes != au.size())
        return {"trailing data after DTS-HD access unit", parsed.consumed_bytes};
    if (!parsed.has_hd()) return {"missing DTS-HD ExSS", parsed.consumed_bytes};
    // TS 102 114 §7.5.2, Table 7-2. inspect_dts_access_unit has already
    // matched explicit ExSS durations to the 48 kHz Core clock.
    if (!parsed.hd.static_fields && declared_samples_ && core.samples != declared_samples_)
        return {"dts_substream_duration_mismatch", parsed.exss_offset};
    const auto assets = std::span(parsed.hd.assets).first(parsed.hd.asset_count);
    if (std::ranges::none_of(assets, &DtsHdAsset::component_count))
        return {"DTS-HD ExSS has no recognized audio component", parsed.exss_offset};

    // IEC 61937-5:2006/AMD1:2019 Table 6, profile 0. Each eight-word
    // carrier frame holds four IEC 60958 frames at an effective 768 kHz.
    std::uint16_t pc{};
    switch (core.samples) {
    case 512: pc = 0x0411; break;  // 8192 IEC frames
    case 1024: pc = 0x0511; break; // 16384 IEC frames
    default: return {"unsupported DTS-HD burst period"};
    }

    // FFmpeg 9.1 spdif, -dtshd_rate 768000. The wrapper carries the
    // unpadded AU length. Pd counts bytes through the next carrier frame
    // boundary, excluding the eight-byte IEC preamble.
    constexpr std::uint8_t prefix[]{1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe};
    constexpr std::size_t wrapper = sizeof(prefix) + 2;
    constexpr std::size_t stride = 8 * 2;
    const auto frames = static_cast<std::uint16_t>(core.samples * 4);
    const auto used = 8 + wrapper + au.size();
    const auto pd = ((used + stride - 1) / stride) * stride - 8;
    if (pd > frames * stride - detail::iec61937_overhead)
        return {"DTS-HD access unit exceeds burst capacity", parsed.exss_offset};

    std::vector<std::uint8_t> payload(wrapper + au.size());
    std::ranges::copy(prefix, payload.begin());
    payload[sizeof(prefix)] = static_cast<std::uint8_t>(au.size() >> 8);
    payload[sizeof(prefix) + 1] = static_cast<std::uint8_t>(au.size());
    std::ranges::copy(au, payload.begin() + wrapper);
    auto burst = detail::pack_iec61937_be(payload, 192000, 8, frames, pc, static_cast<std::uint16_t>(pd));
    if (parsed.hd.static_fields) declared_samples_ = core.samples;
    return {{}, 0, std::move(burst)};
}

} // namespace ooa
