// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace ooa::detail {

// One NFC-HOA component, converted from the production loudspeaker radius to
// the playback radius. J. Daniel, AES 23rd Conference (2003), paper 16,
// eqs. 10, 13, 23 and 25: H = F_n(reference, s) / F_n(playback, s).
// The complete state belongs to the component and can be copied on a seek.
class HoaNfcFilter {
public:
    static constexpr bool valid_radius(double metres) noexcept {
        return metres >= 0.1 && metres <= 100.0;
    }

    static constexpr bool valid_sample_rate(std::uint32_t rate) noexcept {
        return rate >= 8000 && rate <= 384000;
    }

    // A missing or zero nfcRefDist bypasses this profile at the renderer.
    [[nodiscard]] static std::optional<HoaNfcFilter> create(std::uint32_t order, std::uint32_t sample_rate,
                                                          double reference_m, double playback_m) noexcept {
        if (!valid_radius(reference_m) || !valid_radius(playback_m)) return std::nullopt;
        HoaNfcFilter filter;
        if (order == 0 || reference_m == playback_m) return filter;
        if (order > 7 || !valid_sample_rate(sample_rate)) return std::nullopt;

        // With t = c/(r s), F_n = sum_k (n+k)!/((n-k)! k!) (t/2)^k.
        // Real factors 1 + a t + b t^2, obtained by pairing conjugate roots
        // of the reverse Bessel polynomial x^n F_n(t=1/x). An odd order
        // starts with a single real root (b = 0).
        struct Factor {
            double a, b;
        };
        static constexpr Factor factors[7][4]{
            {{1, 0}},
            {{3, 3}},
            {{2.3221853546260856, 0}, {3.6778146453739144, 6.4594326934833655}},
            {{5.7924212056407445, 9.14013089027793}, {4.2075787943592555, 11.4878004768712}},
            {{3.6467385953296434, 0}, {6.7039127983070665, 14.272480513279948},
             {4.64934860636329, 18.156315313452236}},
            {{8.496718791726728, 18.801130589570516}, {7.47141671265163, 20.85282317739635},
             {5.031864495621643, 26.514025344068052}},
            {{4.971786858527936, 0}, {9.516581056309258, 25.666444752769035},
             {8.140278327276276, 28.936546093263967}, {5.371353757886531, 36.59678515687745}}
        };
        filter.count_ = (order + 1) / 2;
        filter.ratio_ = playback_m / reference_m;
        filter.step_ = 343.0 / (2.0 * sample_rate * playback_m);
        for (unsigned i = 0; i < filter.count_; ++i) {
            const auto [a, b] = factors[order - 1][i];
            const double b_step = b * filter.step_;
            filter.sections_[i] = {a, b_step, 1 / (1 + filter.step_ * (a + b_step))};
        }
        return filter;
    }

    double process(double x) noexcept {
        // Trapezoidal integrators implement t = step (1 + z^-1)/(1 - z^-1)
        // without subtracting nearly equal biquad coefficients at low
        // frequencies. Solve h + a v + u = x with v = t h and u = b t v.
        // The numerator uses the same states with t scaled by the radius ratio.
        for (unsigned i = 0; i < count_; ++i) {
            auto& s = sections_[i];
            const double h = (x - (s.a + s.b_step) * s.first - s.second) * s.inverse;
            const double v = s.first + step_ * h;
            const double u = s.second + s.b_step * v;
            s.first += 2 * step_ * h;
            s.second += 2 * s.b_step * v;
            x = h + ratio_ * (s.a * v + ratio_ * u);
        }
        return x;
    }

private:
    HoaNfcFilter() = default;
    struct Section {
        double a, b_step, inverse;
        double first{}, second{};
    };
    std::array<Section, 4> sections_{};
    unsigned count_{};
    double ratio_{}, step_{};
};

} // namespace ooa::detail
