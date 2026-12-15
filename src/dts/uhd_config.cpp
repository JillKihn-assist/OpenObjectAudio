// SPDX-License-Identifier: Apache-2.0
#include "uhd_config.hpp"
#include "uhd_layout.hpp"

#include <ooa/bit_reader.hpp>

#include <algorithm>
#include <bit>
#include <initializer_list>

namespace ooa::dts {
namespace {

using Bytes = std::span<const std::uint8_t>;

struct Box {
    std::string_view type;
    std::size_t header, size;
};

// ISO/IEC 14496-12 §4.2. All boxes here are nested, so an extent to EOF
// (size zero) cannot establish a child boundary.
std::optional<Box> child(Bytes bytes) noexcept {
    BitReader bits(bytes);
    std::uint64_t size;
    if (!bits.read(32, size) || !bits.skip(32) || (size == 1 && !bits.read(64, size)))
        return {};
    const std::string_view type(reinterpret_cast<const char*>(bytes.data() + 4), 4);
    const auto header = bits.position() / 8 + (type == "uuid" ? 16 : 0);
    if (size < header || size > bytes.size()) return {};
    return Box{type, header, static_cast<std::size_t>(size)};
}

UhdConfigResult fail(std::string_view error, std::size_t offset) noexcept {
    return {.error = error, .offset = offset};
}

// TS 103 491 Table B-5 assigns one bit per speaker. In Table 7-28
// symmetric pairs share a bit, and the high and top pairs at 45 and
// 60 degrees respectively share OOA roles.
std::uint32_t speaker_bit(const Speaker& speaker) noexcept {
    using enum SpeakerRole;
    const auto upper = [&](std::uint32_t high, std::uint32_t top) -> std::uint32_t {
        if (!speaker.position) return 0u;
        if (speaker.position->elevation == 45) return high;
        if (speaker.position->elevation == 60) return top;
        return 0u;
    };
    switch (speaker.role) {
    case centre:                return 0x00000001;
    case front_left:            return 0x00000002;
    case front_right:           return 0x00000004;
    case surround_left:         return 0x00000008;
    case surround_right:        return 0x00000010;
    case lfe:                   return 0x00000020;
    case back_centre:           return 0x00000040;
    case rear_left:             return 0x00000080;
    case rear_right:            return 0x00000100;
    case side_left:             return 0x00000200;
    case side_right:            return 0x00000400;
    case front_left_of_centre:  return 0x00000800;
    case front_right_of_centre: return 0x00001000;
    case top_front_left:        return upper(0x00002000, 0x10000000);
    case top_front_centre:      return 0x00004000;
    case top_front_right:       return upper(0x00008000, 0x20000000);
    case lfe2:                  return 0x00010000;
    case wide_left:             return 0x00020000;
    case wide_right:            return 0x00040000;
    case top_centre:            return 0x00080000;
    case top_middle_left:       return 0x00100000;
    case top_middle_right:      return 0x00200000;
    case top_rear_centre:       return 0x00400000;
    case top_rear_left:         return upper(0x00800000, 0x40000000);
    case top_rear_right:        return upper(0x01000000, 0x80000000);
    case bottom_front_centre:   return 0x02000000;
    case bottom_front_left:     return 0x04000000;
    case bottom_front_right:    return 0x08000000;
    default:                    return 0;
    }
}

} // namespace

std::uint32_t uhd_channel_mask(std::span<const Speaker> layout) noexcept {
    if (!validate_layout(layout, LayoutPurpose::source_description)) return 0;
    std::uint32_t mask = 0;
    for (const auto& speaker : layout) {
        const auto bit = speaker_bit(speaker);
        if (!bit) return 0;
        mask |= bit;
    }
    return mask;
}

bool matches_ace_layout(const UhdConfig& config, std::span<const Speaker> layout) noexcept {
    return layout.size() == config.waveforms && config.channel_mask && uhd_channel_mask(layout) == config.channel_mask;
}

UhdConfigResult parse_uhd_config(std::string_view fourcc, Bytes entry) noexcept {
    if (fourcc != "dtsx" && fourcc != "dtsy")
        return fail("unsupported_dts_uhd_sample_entry", 0);
    if (entry.size() < 28) return fail("invalid_dts_uhd_sample_entry", entry.size());
    const auto field = [&](std::size_t i) { return unsigned{entry[i]} << 8 | entry[i + 1]; };
    if (field(8)) return fail("unsupported_dts_uhd_sample_entry_version", 8);
    for (const auto at : {0u, 2u, 4u, 10u, 12u, 14u, 20u, 22u})
        if (field(at)) return fail("invalid_dts_uhd_sample_entry_reserved", at);

    UhdConfig config;
    config.data_reference_index = field(6);
    config.waveforms = field(16);
    if (!config.data_reference_index) return fail("invalid_dts_uhd_data_reference", 6);
    if (!config.waveforms) return fail("invalid_dts_uhd_waveforms", 16);
    if (field(18) != 16) return fail("invalid_dts_uhd_sample_size", 18);

    Bytes udts;
    std::size_t base = 0;
    for (std::size_t at = 28; at < entry.size();) {
        const auto box = child(entry.subspan(at));
        if (!box) return fail("invalid_dts_uhd_child_box", at);
        if (box->type == "udts") {
            if (base) return fail("invalid_dts_uhd_duplicate_udts", at);
            base = at + box->header;
            udts = entry.subspan(base, box->size - box->header);
        }
        at += box->size;
    }
    if (!base) return fail("invalid_dts_uhd_missing_udts", entry.size());

    // ETSI TS 103 491 V1.2.1 Tables B-2 to B-8.
    BitReader bits(udts);
    std::uint64_t profile, duration, payload, count, mask, clock, shift, representation, stream, expansion;
    if (!bits.read(6, profile) || !bits.read(2, duration) || !bits.read(3, payload) ||
        !bits.read(5, count) || !bits.read(32, mask) || !bits.read(1, clock) ||
        !bits.read(2, shift) || !bits.read(3, representation) || !bits.read(3, stream) ||
        !bits.read(1, expansion))
        return fail("invalid_dts_uhd_udts", base + udts.size());
    if ((fourcc == "dtsx") != (profile == 0)) return fail("invalid_dts_uhd_profile", base);
    // MP4RA also assigns dtsy to profiles above 3.
    if (profile > 1) return fail("unsupported_dts_uhd_profile", base);
    if (payload == 7) return fail("invalid_dts_uhd_max_payload", base + 1);
    config.profile = static_cast<unsigned>(profile + 2);
    config.frame_ticks = 512u << duration;
    config.max_payload = 2048u << payload;
    config.presentations = static_cast<unsigned>(count + 1);
    config.channel_mask = static_cast<unsigned>(mask);
    config.clock_rate = clock ? 48000 : 44100;
    config.sample_rate = config.clock_rate << shift;
    config.representation = static_cast<unsigned>(representation);
    config.stream_index = static_cast<unsigned>(stream);
    if (field(24) != config.clock_rate || field(26)) return fail("invalid_dts_uhd_sample_rate", 24);
    if ((representation < 3 && !mask) || (representation == 3 && mask != 6) ||
        (representation > 3 && mask))
        return fail("invalid_dts_uhd_channel_mask", base + 2);
    // B.2.2.2 counts all coded waveforms. Profile 3 beds can share signals
    // or leave some inactive, so check the default mask and waveform count
    // independently against the decoded access unit.
    if (mask && (config.profile == 2 || (representation != 0 && config.presentations == 1)) &&
        std::popcount(mask) != static_cast<int>(config.waveforms))
        return fail("invalid_dts_uhd_waveforms", 16);

    std::uint64_t tags;
    if (!bits.read(config.presentations, tags) || !bits.align_to_byte())
        return fail("invalid_dts_uhd_tag_flags", base + udts.size());
    if (config.profile == 2) {
        // F.2.2 specifies one presentation. F.2.3 lists code 1, which
        // B.2.2.3.2 maps to two. Preserve the signalled count in either case.
        if (duration != 1) return fail("invalid_dts_uhd_profile2_duration", base);
        if (payload || count > 1) return fail("invalid_dts_uhd_profile2_header", base + 1);
        constexpr std::uint64_t lfe = 0x00010020;
        if (!mask || std::popcount(mask & lfe) > 1 || std::popcount(mask & ~lfe) > 9)
            return fail("invalid_dts_uhd_profile2_layout", base + 2);
        if (!clock || shift || stream) return fail("invalid_dts_uhd_profile2_stream", base + 6);
        if (tags) return fail("invalid_dts_uhd_profile2_tags", base + 7);
    }

    std::size_t at = bits.position() / 8;
    for (unsigned i = 0; i < config.presentations; ++i) {
        if (!(tags & (1ULL << (config.presentations - 1 - i)))) continue;
        auto& tag = config.presentation_tags[i].emplace();
        if (tag.size() > udts.size() - at) return fail("invalid_dts_uhd_tag", base + at);
        std::copy_n(udts.data() + at, tag.size(), tag.begin());
        at += tag.size();
    }
    // B.2.2.3.3 permits unknown private boxes filling the rest of udts.
    if ((expansion != 0) != (at < udts.size()))
        return fail("invalid_dts_uhd_expansion", base + at);
    while (at < udts.size()) {
        const auto box = child(udts.subspan(at));
        if (!box) return fail("invalid_dts_uhd_expansion_box", base + at);
        at += box->size;
    }
    return {config};
}

} // namespace ooa::dts
