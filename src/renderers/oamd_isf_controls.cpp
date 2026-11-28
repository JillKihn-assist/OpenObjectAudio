// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>

namespace ooa::oamd_render {
OamdRenderError isf_control_row(const Target& target, OamdIsfSlot slot, const OamdTrimConfig& trim,
                                bool warp, std::vector<double>& row) {
    using Error = OamdRenderError;
    const bool reference_profile = target.profile == OamdRenderProfile::ooa_isf_reference_v1;
    if (warp && !reference_profile) return Error::unsupported_warp;

    const bool middle = slot.ring == OamdRing::middle;
    const bool custom = trim.mode == OamdTrimMode::custom;
    double scale = 1, balance = 0;
    bool angular_trim = false;
    if ((target.profile == OamdRenderProfile::ooa_room_v1 || reference_profile) && custom) {
        balance = (middle ? trim.balance_listener : trim.balance_top_bottom).value_or(0);
        if (balance != 0 && !reference_profile) return Error::unsupported_balance;
        const double surround = trim.surround_db.value_or(0), height = trim.height_db.value_or(0);
        // Capped surround/height trim ranges from 0 to s on M and h to min(s,h) on U/L/Z.
        const bool constant = middle ? surround == 0 : height <= surround;
        angular_trim = !constant || (middle && target.mid == 0 && trim.centre_db.value_or(0) != 0);
        if (angular_trim && !reference_profile) return Error::unsupported_isf_trim;
        if (!middle) scale = std::pow(10., height / 20);
    }
    const auto* coefficients = isf_row(target.isf, slot);
    if (!coefficients) return Error::missing_isf_matrix;
    row.resize(coefficients->size());
    std::ranges::transform(*coefficients, row.begin(), [scale](float coefficient) { return coefficient * scale; });
    if (!reference_profile) return Error::none;

    // A matching target matrix implies prepare_isf() also initialized the reference geometry.
    const auto& reference = *target.reference;
    const auto* sends = isf_row(reference.matrices, slot);
    if (!sends) return Error::missing_isf_matrix;
    if (!warp && balance == 0 && !angular_trim) return Error::none;

    const auto& [positions, channels] = reference.speakers;
    const double ring_height = middle ? 0. : 1.;
    for (std::size_t k = 0; k < isf_reference_roles.size(); ++k) {
        const double send = (*sends)[k];
        if (send == 0) continue;
        auto q = coordinate(isf_reference_roles[k]);
        const double y = controlled_y(q[1], warp, balance);
        const double db = custom ? trim_db(trim, target, {q[0], y, ring_height}) : 0.;
        const double gain = std::pow(10., db / 20);
        const auto& neutral = reference.neutral_sends[k];
        if (q[1] == y) {
            const double delta = send * (gain - scale);
            for (std::size_t j = 0; j < channels.size(); ++j) row[channels[j]] += delta * neutral[j];
        } else {
            q[1] = y;
            const auto moved = point_gains(positions, q);
            for (std::size_t j = 0; j < channels.size(); ++j) {
                // Equal scale cancels exactly wherever the target projects both positions identically.
                const double delta = gain == scale ? scale * (moved[j] - neutral[j])
                                                   : gain * moved[j] - scale * neutral[j];
                row[channels[j]] += send * delta;
            }
        }
    }
    return Error::none;
}
} // namespace ooa::oamd_render
