// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "internal.hpp"
#include "../renderers/mix_levels.hpp"

#include <algorithm>

namespace host {

// One selected programme on the original decoder frame. A dependency's
// measurements describe its own programme, even when its objects are active.
struct DtsPlayback {
    ooa_dts_playback config{};
    uint32_t presentation{};
    std::optional<double> power;

    static bool accepts(const ooa_frame& frame) {
        return frame.dts.profile == OOA_DTS_UHD_ACE ||
               (frame.dts.profile == OOA_DTS_UHD_XLL && frame.dts.uhd_presentation_index != UINT32_MAX);
    }

    void prepare(const ooa_frame& frame, ooa::detail::MixLevels& levels, ooa_dts_playback_info& info) const {
        info.active = 1;
        info.drc = config.drc;
        info.drc_status = config.drc ? OOA_DTS_DRC_MISSING : OOA_DTS_DRC_DISABLED;
        info.presentation_index = frame.dts.profile == OOA_DTS_UHD_ACE ? 0 : frame.dts.uhd_presentation_index;
        const auto& rows = frame.uhd_static_metadata;
        const auto it = std::ranges::find(rows, info.presentation_index, &ooa_dts_uhd_static_metadata::presentation_index);
        if (it == rows.end()) return;
        const auto measurements = std::span(it->measurements).first(it->available_measurements);
        // TS 103 491 Table 7-10, complete audio presentation.
        const auto m = std::ranges::find(measurements, 1u, &ooa_dts_uhd_measurement::asset_type);
        if (m == measurements.end()) return;
        info.loudness_known = 1;
        levels.reference_db = info.measured_loudness = m->integrated_loudness;
        // A measurement may arrive before the first playable waveform.
        // Leave the detector unseeded and report only the authored value.
        if (frame.dts.uhd_pbr.muted) {
            if (config.drc) info.drc_status = OOA_DTS_DRC_PENDING;
            return;
        }
        if (config.target_known)
            levels.normalization_db = info.normalization_db = config.target_loudness - m->integrated_loudness;
        if (!config.drc) return;
        if (!it->complete) {
            info.drc_status = OOA_DTS_DRC_PENDING;
            return;
        }

        const auto& profile = it->profiles[config.drc - 1];
        if (!profile.curve_present) {
            info.drc_status = OOA_DTS_DRC_DEFAULT;
            return;
        }
        info.curve_index = profile.curve_index;
        if (profile.curve_index != 15) {
            info.drc_status = profile.curve_index ? OOA_DTS_DRC_PRESET : OOA_DTS_DRC_NONE;
            return;
        }
        info.drc_status = OOA_DTS_DRC_APPLIED;
        std::ranges::copy(profile.curve_parameters, levels.curve.emplace().begin());
        if (profile.smoothing_present) {
            info.custom_smoothing = 1;
            std::ranges::copy(profile.smoothing_parameters, levels.smoothing.emplace().begin());
        }
        if (presentation == info.presentation_index) levels.power = power;
    }

    template<class Renderer>
    ooa::RenderResult process(Renderer& renderer, const ooa_frame& frame, ooa_dts_playback_info& info) {
        ooa::detail::MixLevels levels;
        prepare(frame, levels, info);
        auto result = levels.render(renderer, *frame.scene);
        if (result.audio) {
            // Commit alongside panning and filter history. Bypassing DRC
            // clears the old envelope before a later curve takes effect.
            presentation = info.presentation_index;
            power = levels.power;
            info.drc_min_db = levels.min_db;
            info.drc_max_db = levels.max_db;
        }
        return result;
    }
};

} // namespace host
