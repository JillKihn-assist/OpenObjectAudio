// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_hd_burst.hpp>

#include <ooa/dts_access_unit.hpp>
#include "../dts/lbr_clock.hpp"
#include "../dts/lbr_frame.hpp"
#include "iec61937_internal.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace ooa {

Iec61937Result pack_iec61937_dts_hd(std::span<const std::uint8_t> au) {
    return DtsHdBurstPacker{}.push(au);
}

Iec61937Result DtsHdBurstPacker::push(std::span<const std::uint8_t> au) {
    const auto parsed = inspect_dts_access_unit(au, true);
    if (parsed.status == DtsProbeStatus::error) return {parsed.error, parsed.byte_offset};
    const auto& core = parsed.core;
    if (parsed.consumed_bytes != au.size())
        return {"trailing data after DTS-HD access unit", parsed.consumed_bytes};
    if (!parsed.has_hd()) return {"missing DTS-HD ExSS", parsed.consumed_bytes};
    const auto& hd = parsed.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    if (std::ranges::none_of(assets, &DtsHdAsset::component_count))
        return {"DTS-HD ExSS has no recognized audio component", parsed.exss_offset};

    // TS 102 114 §7.5.2, Tables 7-2 and 7-3. ExSS duration is measured
    // in reference ticks, independent of the rate of any decoded asset.
    if (!hd.static_fields && declared_clock_ && declared_core_ != parsed.has_core())
        return {"DTS-HD inherited presentation changed Core presence", parsed.exss_offset};
    unsigned clock = hd.static_fields ? hd.reference_clock : declared_clock_;
    unsigned ticks = hd.static_fields ? hd.duration_samples : declared_ticks_;
    unsigned lbr_assets{};
    if (parsed.has_core()) {
        if (core.termination || (core.sample_rate != 32000 && core.sample_rate != 44100 && core.sample_rate != 48000))
            return {"expected a normal 32, 44.1 or 48 kHz DTS-HD Core"};
        // The AU parser already checked the explicit declaration.
        if (!hd.static_fields && clock && core.samples * clock != ticks * core.sample_rate)
            return {"dts_substream_duration_mismatch", parsed.exss_offset};
        clock = core.sample_rate;
        ticks = core.samples;
    } else {
        if (!clock) return {"standalone DTS-HD requires initial ExSS timing"};
        const auto presentations = std::span(hd.presentations).first(hd.presentation_count);
        if (std::ranges::any_of(presentations, &DtsHdPresentation::core_present))
            return {"missing DTS-HD Core presentation"};
        for (const auto& asset : assets) {
            using enum DtsHdComponentKind;
            if (asset.component_mask == static_cast<unsigned>(xll) && !asset.xll.has_core_residual) continue;
            if (asset.component_mask != static_cast<unsigned>(lbr))
                return {"expected independent XLL or LBR", asset.byte_offset};

            // TS 102 114 §§9.3, 9.6.1 and E.2.2.3.2. Only an initialization
            // header changes the LBR duration. Each continuing asset already
            // matched the previous ExSS interval, regardless of its PCM rate.
            const auto& component = asset.components[0];
            const auto id = 1u << asset.index;
            unsigned samples = declared_ticks_, rate = declared_clock_;
            if (component.header_bytes == 16) {
                const auto init = dts::lbr::read_initialization(au.subspan(component.byte_offset).first<16>());
                rate = init.rate;
                samples = dts::lbr_clock(rate, init.flags).frames;
                if (!rate || !samples) return {"unsupported DTS LBR timing", component.byte_offset};
            } else if (!(lbr_assets_ & id)) {
                return {"standalone DTS LBR requires initialization", component.byte_offset};
            }
            if (samples * clock != ticks * rate)
                return {"dts_substream_duration_mismatch", component.byte_offset};
            lbr_assets |= id;
        }
    }

    // IEC 61937-5:2006/AMD1:2019 Table 6, profile 0. A carrier frame
    // contains one or four IEC 60958 frames. Pc codes 6 and 7 are reserved.
    const std::uint16_t channels = carrier_ == Carrier::two_channel ? 2 : 8;
    const auto frames = ticks * 4;
    const auto period = frames * (channels / 2);
    if (ticks < 512 || !std::has_single_bit(period) || period > 16384)
        return {"unsupported DTS-HD burst period"};
    const auto pc = static_cast<std::uint16_t>(0x11 | ((std::countr_zero(period) - 9) << 8));

    // FFmpeg 9.1 spdif, -dtshd_rate 768000. The wrapper carries the
    // unpadded AU length. Pd extends to a 16-byte boundary even for two
    // lanes, excluding the eight-byte IEC preamble.
    constexpr std::uint8_t prefix[]{1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe};
    constexpr std::size_t wrapper = sizeof(prefix) + 2;
    constexpr std::size_t alignment = 16;
    const auto used = 8 + wrapper + au.size();
    const auto pd = ((used + alignment - 1) / alignment) * alignment - 8;
    if (pd > period * 4 - detail::iec61937_overhead)
        return {"DTS-HD access unit exceeds burst capacity", parsed.exss_offset};

    std::vector<std::uint8_t> payload(wrapper + au.size());
    std::ranges::copy(prefix, payload.begin());
    payload[sizeof(prefix)] = static_cast<std::uint8_t>(au.size() >> 8);
    payload[sizeof(prefix) + 1] = static_cast<std::uint8_t>(au.size());
    std::ranges::copy(au, payload.begin() + wrapper);
    auto burst = detail::pack_iec61937_be(payload, clock * 4, channels, static_cast<std::uint16_t>(frames), pc,
                                          static_cast<std::uint16_t>(pd));
    lbr_assets_ = lbr_assets;
    if (hd.static_fields) {
        declared_clock_ = hd.reference_clock;
        declared_ticks_ = hd.duration_samples;
        declared_core_ = parsed.has_core();
    }
    return {{}, 0, std::move(burst)};
}

} // namespace ooa
