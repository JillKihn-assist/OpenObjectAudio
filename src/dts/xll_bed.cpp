// SPDX-License-Identifier: Apache-2.0
#include "xll_bed.hpp"
#include "xll.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

namespace ooa::dts {
namespace {
using Failure = DtsDecodeFailure;
using enum SpeakerRole;

// TS 102 114 Tables 6-22 and 7-10. The XLL mask has one bit per
// speaker. The ExSS group mask uses a single bit for a left/right pair.
constexpr struct {
    unsigned bit, group;
    SpeakerRole role;
} order[] = {
    {0x002, 0x002, front_left}, {0x004, 0x002, front_right},
    {0x001, 0x001, centre},     {0x020, 0x008, lfe},
    {0x008, 0x004, surround_left}, {0x010, 0x004, surround_right},
    {0x200, 0x800, side_left},  {0x400, 0x800, side_right},
    {0x080, 0x040, rear_left},  {0x100, 0x040, rear_right},
};

// Only the side + rear 7.1 presentation uses Core surrounds for Lss/Rss.
// In layouts with dedicated Ls/Rs, those references belong to Ls/Rs.
SpeakerRole core_role(SpeakerRole role, unsigned bed_mask) {
    if (bed_mask == 0x7a7) {
        if (role == side_left) return surround_left;
        if (role == side_right) return surround_right;
    }
    return role;
}

// §8.5.5 restores the original channel order before the lossy signals are combined.
void add_core(std::span<const CorePlane> core, SpeakerRole role, const xll::ChannelSet& set, unsigned ch) {
    if (role == lfe)
        throw std::string_view("unsupported_dts_xll_lfe_residual");
    const auto reference = std::ranges::find(core, role, &CorePlane::role);
    auto samples = set.pcm[ch];
    if (reference == core.end() || reference->samples.size() != samples.size())
        throw std::string_view("unsupported_dts_xll_core_binding");

    // Restore the Core contribution at the MSB split point. The unsigned
    // low words already assembled by decode_segments stay unchanged.
    const unsigned shift = set.split[ch].shift;
    const unsigned drop = 24 - set.bits + shift;
    const auto half = (std::int64_t{1} << drop) / 2;
    const auto limit = std::int64_t{1} << (set.bits - 1);
    for (unsigned i = 0; i < samples.size(); ++i) {
        const auto high = (reference->samples[i] + half) >> drop;
        const auto combined = samples[i] + high * (std::int64_t{1} << shift);
        if (combined < -limit || combined >= limit) throw std::string_view("dts_xll_pcm_range");
        samples[i] = static_cast<std::int32_t>(combined);
    }
}

DtsPcmResult decode_bed(const DtsAccessUnitResult& unit, xll::Bytes exss, const HdLayout& layout,
                        std::span<const CorePlane> core) try {
    const auto& asset = unit.hd.assets[0];
    const auto& component = asset.components[0];
    const auto& frame = asset.xll;
    if ((asset.component_mask & ~1u) != static_cast<unsigned>(DtsHdComponentKind::xll) ||
        !frame.navi_bytes || component.byte_count != frame.byte_count || asset.xll_delay_frames ||
        frame.channel_sets > 2 || !frame.direct_speaker_mask)
        return {.error = "expected one complete single-band XLL frame with direct speaker masks",
                .failure = Failure::unsupported};
    if (frame.has_core_residual && (core.empty() || layout.rate != unit.core.sample_rate))
        return {.error = "XLL residual requires decoded Core PCM", .failure = Failure::unsupported};

    const auto frames = frame.samples_per_segment * frame.segments;
    if (!layout.matches(unit, frames, layout.rate))
        return {.error = "DTS access unit duration mismatch", .failure = Failure::corrupt};

    // A direct mask from the AU parser has one unique bit per coded channel
    // across all sets. Bound the allocation before constructing plane views.
    if (frames > 8192 || layout.channels > 8 || static_cast<unsigned>(std::popcount(frame.direct_speaker_mask)) != layout.channels)
        return {.error = "unsupported DTS-HD XLL bed size", .failure = Failure::unsupported};
    unsigned groups{}, active{};
    for (const auto& channel : order) {
        if (channel.bit & frame.direct_speaker_mask) groups |= channel.group;
    }
    for (const auto& channel : order) {
        if (channel.group & groups) active |= channel.bit;
    }
    if (active != frame.direct_speaker_mask || (layout.groups && groups != layout.groups))
        return {.error = "unsupported or inconsistent XLL speaker assignment", .failure = Failure::unsupported};

    auto data = exss.subspan(component.byte_offset, component.byte_count).subspan(component.header_bytes);
    std::array<xll::ChannelSet, 2> sets;
    auto used = std::span(sets).first(frame.channel_sets);
    std::vector<std::int32_t> pcm(layout.channels * frames);
    auto planes = std::span(pcm);
    for (auto& set : used) {
        set = xll::read_set(data, frame, layout.rate, xll::Carrier::bed);
        if (set.primary != (&set == used.data()))
            return {.error = "expected one primary XLL set followed by supplementary feeds",
                    .failure = Failure::unsupported};
        // ExSS reports the asset ceiling. The set carries its effective
        // precision independently of its 16- or 24-bit storage width.
        if (set.bits > layout.bits)
            return {.error = "XLL precision exceeds ExSS maximum", .failure = Failure::corrupt};
        for (auto& plane : std::span(set.pcm).first(set.channels)) {
            plane = planes.first(frames);
            planes = planes.subspan(frames);
        }
    }
    // The following height/object extension, if any, is outside the coded bed.
    xll::decode_segments(data, frame, used, xll::Carrier::bed);

    DtsPcmResult result;
    result.profile = DtsPcmProfile::hd_ma;
    result.frames = frames;
    result.channels = layout.channels;
    result.sample_rate = layout.rate;
    result.pcm.resize(pcm.size());
    for (const auto& channel : order) {
        for (const auto& set : used) {
            if (!(channel.bit & set.speaker_mask)) continue;
            // Channel order is local to each set, not the union of masks.
            const auto source = static_cast<unsigned>(std::popcount(set.speaker_mask & (channel.bit - 1)));
            if (set.residual_mask & (1u << source))
                add_core(core, core_role(channel.role, frame.direct_speaker_mask), set, source);
            const auto scale = std::ldexp(1.0f, 1 - static_cast<int>(set.bits));
            const auto dest = result.speakers.size();
            for (unsigned i = 0; i < frames; ++i)
                result.pcm[i * layout.channels + dest] = static_cast<float>(set.pcm[source][i]) * scale;
            result.speakers.push_back(channel.role);
        }
    }
    return result;
} catch (std::string_view error) {
    return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt};
}
} // namespace

DtsPcmResult XllBedDecoder::decode(xll::Bytes bytes) {
    const auto unit = inspect_dts_access_unit(bytes, true);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    return decode(unit, bytes.subspan(unit.exss_offset), {});
}

DtsPcmResult XllBedDecoder::decode(const DtsAccessUnitResult& unit, xll::Bytes exss,
                                   std::span<const CorePlane> core) {
    if (!unit.has_hd())
        return {.error = "expected an XLL extension substream", .failure = Failure::unsupported};
    auto next = layout_;
    if (const auto error = configure_hd(unit, next); !error.empty())
        return {.error = error, .failure = Failure::unsupported};
    auto result = decode_bed(unit, exss, next, core);
    if (result) layout_ = next;
    return result;
}

} // namespace ooa::dts
