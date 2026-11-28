// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>

namespace ooa::oamd_render {
OamdRenderError isf_control_row(const Target& target, OamdIsfSlot slot, const OamdTrimConfig& trim,
                                bool warp, std::vector<double>& row) {
    using Error = OamdRenderError;
    if (warp) return Error::unsupported_warp;

    double scale = 1;
    if (target.profile == OamdRenderProfile::ooa_room_v1 && trim.mode == OamdTrimMode::custom) {
        // OOA room v1 assigns |z|=0 to M and |z|=1 to U/L/Z.
        const bool middle = slot.ring == OamdRing::middle;
        const auto balance = middle ? trim.balance_listener : trim.balance_top_bottom;
        if (balance.value_or(0) != 0) return Error::unsupported_balance;
        const double surround = trim.surround_db.value_or(0), height = trim.height_db.value_or(0);
        // The capped trim is monotone in y for nonpositive s,h. Its endpoints
        // are (0,s) on M and (h,min(s,h)) on U/L/Z; equal endpoints give a constant ring.
        const bool constant = middle ? surround == 0 : height <= surround;
        if (!constant ||
            (middle && target.mid == 0 && trim.centre_db.value_or(0) != 0))
            return Error::unsupported_isf_trim;
        if (!middle) scale = std::pow(10., height / 20);
    }
    const auto* coefficients = isf_row(target, slot);
    if (!coefficients) return Error::missing_isf_matrix;
    row.resize(coefficients->size());
    std::ranges::transform(*coefficients, row.begin(), [scale](float coefficient) { return coefficient * scale; });
    return Error::none;
}
} // namespace ooa::oamd_render
