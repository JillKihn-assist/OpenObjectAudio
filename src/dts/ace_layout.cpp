// SPDX-License-Identifier: Apache-2.0
#include "ace_layout.hpp"
#include "ace.hpp"

#include <algorithm>
#include <iterator>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;
using enum SpeakerRole;

// TS 103 491 Tables 7-27 and 7-28. A mask bit names a singleton or a
// symmetric pair. The transport descriptor uses a different bit per speaker.
constexpr unsigned presets[] = {
    0x001, 0x002, 0x006, 0x00f, 0x01f, 0x84b, 0x02f, 0x802f,
    0x486b, 0x886b, 0x3fbfb, 0x003, 0x007, 0x843
};

struct Group {
    SpeakerRole first;
    int azimuth, elevation;
    SpeakerRole second{custom};
};

constexpr Group groups[] = {
    {centre, 0, 0},
    {front_left, 30, 0, front_right},
    {surround_left, 110, 0, surround_right},
    {lfe, 0, 0},
    {back_centre, 180, 0},
    {top_front_left, 45, 45, top_front_right},
    {rear_left, 150, 0, rear_right},
    {top_front_centre, 0, 45},
    {top_centre, 0, 90},
    {front_left_of_centre, 15, 0, front_right_of_centre},
    {wide_left, 60, 0, wide_right},
    {side_left, 90, 0, side_right},
    {lfe2, 0, 0},
    {top_middle_left, 90, 45, top_middle_right},
    {custom, 180, 45}, // rear centre height
    {top_rear_left, 135, 45, top_rear_right},
    {custom, 0, -30}, // bottom centre
    {custom, 45, -30}, // bottom pair
    {top_front_left, 45, 60, top_front_right},
    {top_rear_left, 135, 60, top_rear_right},
};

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
    const auto mask = index < 14 ? presets[index] : bits.read(index == 14 ? 16 : 32);
    if (!mask || (mask >> std::size(groups))) throw "invalid_ace_channel_mask"sv;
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
    SpeakerLayout layout;
    unsigned mono{}, stereo{}, low{};
    for (unsigned i = 0; i < std::size(groups); ++i) {
        if (!(mask & (1u << i))) continue;
        const auto& group = groups[i];
        if (group.first == custom) throw "unsupported_ace_speaker"sv;
        if (group.first == lfe || group.first == lfe2) {
            layout.push_back({group.first, {}, 0});
            ++low;
            continue;
        }

        const double az = group.azimuth, el = group.elevation;
        layout.push_back({group.first, PolarPosition{az, el, 1}, 0});
        if (group.second == custom) {
            ++mono;
        } else {
            layout.push_back({group.second, PolarPosition{-az, el, 1}, 0});
            ++stereo;
        }
    }
    // F.2.2 limits the complete mix to nine full-band channels and one LFE.
    if (mono + 2 * stereo > 9 || low > 1) throw "invalid_ace_profile2_layout"sv;
    if (mono != mono_count || stereo != stereo_count || low != lfe_count)
        throw "invalid_ace_stream_layout"sv;
    // Front and rear height pairs at 45 and 60 degrees have distinct
    // positions but share OOA roles. A layout containing both needs new IDs.
    if (!validate_layout(layout, LayoutPurpose::source_description))
        throw "unsupported_ace_speaker"sv;
    return layout;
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
