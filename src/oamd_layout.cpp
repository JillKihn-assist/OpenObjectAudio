// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd_renderer.hpp>
#include "nominal_speaker.hpp"

#include <algorithm>
#include <stdexcept>

namespace ooa {
SpeakerLayout make_oamd_layout(OamdLayout preset) {
    using Role = SpeakerRole;
    switch (preset) {
    case OamdLayout::stereo: return make_layout(LayoutPreset::stereo);
    case OamdLayout::surround_5_1: return make_layout(LayoutPreset::surround_5_1);
    case OamdLayout::surround_5_1_2_top_side: return make_layout(LayoutPreset::surround_5_1_2_top_side);
    case OamdLayout::surround_7_1_2_top_side: return make_layout(LayoutPreset::surround_7_1_2_top_side);
    case OamdLayout::surround_7_1: {
        auto layout = make_layout(LayoutPreset::surround_7_1_2_top_side);
        std::erase_if(layout, [](const Speaker& s) {
            return s.role == Role::top_side_left || s.role == Role::top_side_right;
        });
        return layout;
    }
    case OamdLayout::surround_5_1_4: {
        auto layout = make_layout(LayoutPreset::itu_2_5_0);
        layout.push_back(detail::nominal_speaker(Role::top_rear_left));
        layout.push_back(detail::nominal_speaker(Role::top_rear_right));
        return layout;
    }
    case OamdLayout::surround_7_1_4: {
        auto layout = make_oamd_layout(OamdLayout::surround_7_1);
        const auto height_layout = make_oamd_layout(OamdLayout::surround_5_1_4);
        const auto first_top = std::ranges::find(height_layout, Role::top_front_left, &Speaker::role);
        layout.insert(layout.end(), first_top, height_layout.end());
        return layout;
    }
    case OamdLayout::surround_9_1_6: {
        // S448 Table A.9 gives these speakers BS.2051 positions M+60, U+030, U+90 and U+135.
        auto layout = make_oamd_layout(OamdLayout::surround_7_1);
        layout.push_back(detail::nominal_speaker(Role::wide_left));
        layout.push_back(detail::nominal_speaker(Role::wide_right));
        layout.push_back(detail::nominal_speaker(Role::top_front_left));
        layout.push_back(detail::nominal_speaker(Role::top_front_right));
        layout.push_back(detail::nominal_speaker(Role::top_side_left));
        layout.push_back(detail::nominal_speaker(Role::top_side_right));
        layout.push_back(detail::nominal_speaker(Role::top_rear_left));
        layout.push_back(detail::nominal_speaker(Role::top_rear_right));
        return layout;
    }
    }
    throw std::invalid_argument("unknown OAMD speaker layout");
}

} // namespace ooa
