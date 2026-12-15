// SPDX-License-Identifier: Apache-2.0
#include "ace_layout.hpp"
#include "ace.hpp"
#include "uhd_layout.hpp"
#include "uhd_static.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;
using enum SpeakerRole;

using uhd_layout_detail::Group;
using uhd_layout_detail::groups;

SpeakerLayout mask_layout(Bits bits, unsigned index, const Format& fmt, bool strict_end) {
    const auto mask = index < std::size(uhd_presets) ? uhd_presets[index] : bits.read(index == 14 ? 16 : 32);
    if (!uhd_layout_detail::valid_mask(mask)) throw "invalid_ace_channel_mask"sv;
    if (index >= 2 && bits.flag()) throw "unsupported_ace_rendering_exception"sv;
    if (bits.flag() && bits.flag() && bits.read(6) != 60) throw "unsupported_ace_object_gain"sv;
    // The alternative header can carry a different object representation.
    if (strict_end && (bits.left() >= 8 || bits.read(bits.left())))
        throw "unsupported_ace_metadata_suffix"sv;
    auto channels = uhd_layout_detail::expand(mask);
    // F.2.2 limits the complete mix to nine full-band channels and one LFE.
    if (channels.mono + 2 * channels.stereo > 9 || channels.low > 1) throw "invalid_ace_profile2_layout"sv;
    if (channels.mono != fmt.mono || channels.stereo != fmt.stereo || channels.low != fmt.lfe)
        throw "invalid_ace_stream_layout"sv;
    // Front and rear height pairs at 45 and 60 degrees have distinct
    // positions but share OOA roles. A layout containing both needs new IDs.
    if (!validate_layout(channels.layout, LayoutPurpose::source_description))
        throw "unsupported_ace_speaker"sv;
    return std::move(channels.layout);
}

SpeakerLayout with_loudness(Bits bits, Format& fmt, bool compatibility) {
    auto parameters = read_full_mix_parameters(bits.cursor());
    if (bits.read(3)) throw "unsupported_ace_presentation"sv;
    const auto index = bits.read(4);
    auto layout = mask_layout(bits, index, fmt, compatibility);
    fmt.static_metadata = std::make_shared<const DtsUhdStaticMetadata>(std::move(parameters));
    return layout;
}
} // namespace

SpeakerLayout read_layout(std::span<const std::uint8_t> metadata, Format& fmt) {
    Bits bits(metadata);
    if (bits.read(8) != 1) throw "unsupported_ace_metadata_chunk"sv;
    if (bits.flag()) throw "invalid_ace_presentation_index"sv;
    // §7.5.2.1 omits the four scale flags. Table 7-5 also occurs on
    // the wire with four zero flags before the static metadata flag.
    if (bits.flag()) return with_loudness(bits, fmt, false);
    if (bits.read(3)) throw "unsupported_ace_presentation"sv;
    auto longer = bits;
    const auto index = bits.read(4);
    if (!index) {
        // Mono with explicit gain can resemble the longer form. Only
        // the short form can identify a single channel in this case.
        auto suffix = bits;
        const auto extended = suffix.read(4);
        if (fmt.mono == 1 && !fmt.stereo && !fmt.lfe && extended >= 8 && suffix.left() < 16)
            return mask_layout(bits, 0, fmt, true);
        return mask_layout(suffix, extended, fmt, false);
    }
    // Presets 8..13 and explicit masks 14..15 start with the same one
    // bit as the longer form's L&D flag. Its minimum record is 23 bits
    // (flag, 8-bit measurement, 6 profile flags, representation, mask, gain).
    if (index < 8 || longer.left() < 23) return mask_layout(bits, index, fmt, true);
    longer.skip(1);
    // A short preset ends in at most 20 bits including alignment. Only
    // an explicit 16/32-bit mask can overlap a complete L&D record.
    if (index < 14) return with_loudness(longer, fmt, true);
    SpeakerLayout compact;
    try {
        compact = mask_layout(bits, index, fmt, true);
    } catch (std::string_view) {
        return with_loudness(longer, fmt, true);
    }
    try {
        with_loudness(longer, fmt, true);
    } catch (std::string_view) {
        return compact;
    }
    throw "unsupported_ace_metadata_prefix"sv;
}

ChannelOrder channel_order(const Packet& sync, std::span<const Speaker> source) {
    ChannelOrder order;
    if (!source.empty()) {
        auto permutation = make_channel_permutation(source, sync.layout);
        if (!permutation) throw "invalid_ace_source_order"sv;
        order.source_for_output = std::move(permutation.source_for_target);
    }
    const auto& format = sync.format;
    order.coded_roles.resize(sync.layout.size());
    for (std::size_t i = 0; i < sync.layout.size();) {
        // read_layout emits each mask group left first, including when
        // two different elevation flags use the same pair of role names.
        const auto first = sync.layout[i].role;
        const auto group = std::ranges::find(groups, first, &Group::first);
        const bool pair = group->second != custom;
        const bool bass = first == lfe || first == lfe2;
        const unsigned width = pair ? 2 : 1;
        const unsigned start = bass ? 0 : format.lfe + (pair ? format.mono : 0);
        const unsigned count = bass ? format.lfe : pair ? format.stereo : format.mono;
        if (!source.empty() || count == 1) {
            const auto slot = source.empty() ? start : order.source_for_output[i];
            if (!source.empty() && (slot < start || slot >= start + width * count ||
                (pair && ((slot - start) % 2 || order.source_for_output[i + 1] != slot + 1))))
                throw "invalid_ace_source_group"sv;
            order.coded_roles[slot] = first;
            if (pair) order.coded_roles[slot + 1] = group->second;
        }
        i += width;
    }
    return order;
}
} // namespace ooa::dts::ace
