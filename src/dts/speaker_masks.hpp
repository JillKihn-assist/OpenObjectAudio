// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>
#include <ooa/speaker_layout.hpp>

#include <span>

namespace ooa::dts {

// TS 102 114 Tables 6-22 and 7-10. In OOA playback order, the first
// mask identifies one XLL feed and the second its ExSS speaker group.
// TS 103 491 Table B-5 shares these 25 individual speaker assignments.
struct HdSpeaker {
    unsigned bit, group;
    SpeakerRole role;
};

inline constexpr HdSpeaker hd_speakers[] = {
    {0x00000002, 0x0002, SpeakerRole::front_left},
    {0x00000004, 0x0002, SpeakerRole::front_right},
    {0x00000001, 0x0001, SpeakerRole::centre},
    {0x00000020, 0x0008, SpeakerRole::lfe},
    {0x00000008, 0x0004, SpeakerRole::surround_left},
    {0x00000010, 0x0004, SpeakerRole::surround_right},
    {0x00000040, 0x0010, SpeakerRole::back_centre},
    {0x00000200, 0x0800, SpeakerRole::side_left},
    {0x00000400, 0x0800, SpeakerRole::side_right},
    {0x00000080, 0x0040, SpeakerRole::rear_left},
    {0x00000100, 0x0040, SpeakerRole::rear_right},
    {0x00000800, 0x0200, SpeakerRole::front_left_of_centre},
    {0x00001000, 0x0200, SpeakerRole::front_right_of_centre},
    {0x00002000, 0x0020, SpeakerRole::top_front_left},
    {0x00008000, 0x0020, SpeakerRole::top_front_right},
    {0x00004000, 0x0080, SpeakerRole::top_front_centre},
    {0x00080000, 0x0100, SpeakerRole::top_centre},
    {0x00800000, 0x8000, SpeakerRole::top_rear_left},
    {0x01000000, 0x8000, SpeakerRole::top_rear_right},
    {0x00400000, 0x4000, SpeakerRole::top_rear_centre},
    {0x00010000, 0x1000, SpeakerRole::lfe2},
    {0x00020000, 0x0400, SpeakerRole::wide_left},
    {0x00040000, 0x0400, SpeakerRole::wide_right},
    {0x00100000, 0x2000, SpeakerRole::top_middle_left},
    {0x00200000, 0x2000, SpeakerRole::top_middle_right},
};

constexpr HdSpeaker hd_speaker(SpeakerRole role) noexcept {
    for (const auto& speaker : hd_speakers)
        if (speaker.role == role) return speaker;
    return {};
}

inline constexpr SpeakerRole es_order[]{SpeakerRole::centre, SpeakerRole::front_left, SpeakerRole::front_right,
                                 SpeakerRole::surround_left, SpeakerRole::surround_right, SpeakerRole::back_centre};

// TS 102 114 Table 5-4. The transmitted order also defines the number
// of primary channels in the coding header. LFE is coded separately.
inline std::span<const SpeakerRole> core_primary_order(unsigned mode) noexcept {
    using enum SpeakerRole;
    static constexpr SpeakerRole programmes[]{centre, centre};
    static constexpr SpeakerRole stereo[]{front_left, front_right};
    static constexpr SpeakerRole front[]{centre, front_left, front_right};
    static constexpr SpeakerRole rear[]{centre, front_left, front_right, back_centre};
    switch (mode) {
    case 0: return std::span(front).first<1>();
    case 1: return programmes;
    case 2: case 3: case 4: return stereo;
    case 5: return front;
    case 6: return std::span(rear).subspan<1>();
    case 7: return rear;
    case 8: return std::span(es_order).subspan<1, 4>();
    case 9: return std::span(es_order).first<5>();
    default: return {};
    }
}

inline bool matches_core(unsigned channels, unsigned groups, std::span<const SpeakerRole> roles, bool has_lfe) noexcept {
    unsigned observed = has_lfe ? hd_speaker(SpeakerRole::lfe).group : 0;
    for (const auto role : roles) observed |= hd_speaker(role).group;
    return channels == roles.size() + has_lfe && (!groups || observed == groups);
}

// A group represents every feed in its pair. Refuse partial pairs or
// speaker bits without an ExSS group rather than dropping a signal.
constexpr unsigned xll_speaker_groups(unsigned mask) noexcept {
    unsigned groups{}, expanded{};
    for (const auto& channel : hd_speakers)
        if (channel.bit & mask) groups |= channel.group;
    for (const auto& channel : hd_speakers)
        if (channel.group & groups) expanded |= channel.bit;
    return expanded == mask ? groups : 0;
}

// The sync described by the directory can belong to a later AU.
// Only a complete frame due at the start of this AU can identify its PCM.
inline unsigned immediate_xll_mask(const DtsHdAsset& asset) noexcept {
    if (asset.xll_delay_frames || !asset.xll.direct_speaker_mask) return 0;
    for (const auto& part : std::span(asset.components).first(asset.component_count))
        if (part.kind == DtsHdComponentKind::xll && part.sync_offset == 0)
            return asset.xll.direct_speaker_mask;
    return 0;
}

} // namespace ooa::dts
