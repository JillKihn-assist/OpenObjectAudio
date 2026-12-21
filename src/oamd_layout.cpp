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
    case OamdLayout::surround_7_1_4:
    case OamdLayout::surround_7_1_6:
    case OamdLayout::surround_9_1_4:
    case OamdLayout::surround_9_1_6: {
        // The extended rooms add M±060 before the upper layer and U±090
        // between the two existing height pairs (S448 Table A.9).
        auto layout = make_oamd_layout(OamdLayout::surround_7_1);
        if (preset == OamdLayout::surround_9_1_4 || preset == OamdLayout::surround_9_1_6) {
            layout.push_back(detail::nominal_speaker(Role::wide_left));
            layout.push_back(detail::nominal_speaker(Role::wide_right));
        }
        layout.push_back(detail::nominal_speaker(Role::top_front_left));
        layout.push_back(detail::nominal_speaker(Role::top_front_right));
        if (preset == OamdLayout::surround_7_1_6 || preset == OamdLayout::surround_9_1_6) {
            layout.push_back(detail::nominal_speaker(Role::top_side_left));
            layout.push_back(detail::nominal_speaker(Role::top_side_right));
        }
        layout.push_back(detail::nominal_speaker(Role::top_rear_left));
        layout.push_back(detail::nominal_speaker(Role::top_rear_right));
        return layout;
    }
    }
    throw std::invalid_argument("unknown OAMD speaker layout");
}

} // namespace ooa
