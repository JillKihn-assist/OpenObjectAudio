// SPDX-License-Identifier: Apache-2.0
#include "ace_layout.hpp"
#include "ace.hpp"
#include "uhd_layout.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;
using enum SpeakerRole;

using uhd_layout_detail::Group;
using uhd_layout_detail::groups;

unsigned read_mask(Bits& bits, bool mono) {
    // Full mix has one presentation (index 0), one implicit static object
    // (ID 256), and no transmitted object navigation or interaction fields.
    if (bits.read(8) != 1) throw "unsupported_ace_metadata_chunk"sv;
    if (bits.flag()) throw "invalid_ace_presentation_index"sv;
    // Table 7-5 carries four absent-scale bits, §7.5.2.1 omits them.
    // Both supported forms have four zero bits: either the scale flags
    // or the absence of loudness metadata and representation type 0.
    if (bits.read(4)) throw "unsupported_ace_presentation"sv;
    auto index = bits.read(4);
    bool omitted = index != 0;
    if (!omitted) {
        // The second nibble may begin with a short-form mono gain flag.
        // Its leading 1 would select a multichannel preset (8..13) or
        // an explicit mask (14..15) requiring at least 16 further bits.
        auto longer = bits;
        const auto extended = longer.read(4);
        omitted = mono && extended >= 8 && longer.left() < 16;
        if (!omitted) {
            bits = longer;
            index = extended;
        }
    }
    const auto mask = index < std::size(uhd_presets) ? uhd_presets[index] : bits.read(index == 14 ? 16 : 32);
    if (!uhd_layout_detail::valid_mask(mask)) throw "invalid_ace_channel_mask"sv;
    if (index >= 2 && bits.flag()) throw "unsupported_ace_rendering_exception"sv;
    if (bits.flag() && bits.flag() && bits.read(6) != 60) throw "unsupported_ace_object_gain"sv;
    // A longer record could be a different representation carrying its own
    // channel mask. Restrict the omitted-flags form to zero alignment.
    if (omitted && (bits.left() >= 8 || bits.read(bits.left())))
        throw "unsupported_ace_metadata_suffix"sv;
    return mask;
}
} // namespace

SpeakerLayout read_layout(std::span<const std::uint8_t> metadata,
                          unsigned mono_count, unsigned stereo_count, unsigned lfe_count) {
    Bits bits(metadata);
    const auto mask = read_mask(bits, mono_count == 1 && !stereo_count && !lfe_count);
    auto channels = uhd_layout_detail::expand(mask, "unsupported_ace_speaker"sv);
    // F.2.2 limits the complete mix to nine full-band channels and one LFE.
    if (channels.mono + 2 * channels.stereo > 9 || channels.low > 1) throw "invalid_ace_profile2_layout"sv;
    if (channels.mono != mono_count || channels.stereo != stereo_count || channels.low != lfe_count)
        throw "invalid_ace_stream_layout"sv;
    // Front and rear height pairs at 45 and 60 degrees have distinct
    // positions but share OOA roles. A layout containing both needs new IDs.
    if (!validate_layout(channels.layout, LayoutPurpose::source_description))
        throw "unsupported_ace_speaker"sv;
    return std::move(channels.layout);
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
