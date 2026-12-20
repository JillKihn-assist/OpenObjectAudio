// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_objects.hpp>
#include <ooa/scene_frame.hpp>

#include <cmath>
#include <span>

namespace ooa::dts {

// Independent fit to the four-decimal grid in TS 103 491 §5.2.2.7.
// Rounding after the fit reproduces all 32 transmitted coefficients.
inline double smoothing_factor(unsigned index) {
    return std::round(9999.88 * std::tanh(0.154755 * index)) / 10000.0;
}

inline LayoutMix& add_mix(SceneElement& element, const DtsUhdRem::Matrix& matrix, unsigned tick,
                          unsigned period, bool fallback = false) {
    auto& mix = element.layout_mixes.emplace_back();
    mix.begin = tick * period;
    mix.end = mix.begin + period;
    mix.extend = matrix.extend;
    mix.fallback = fallback;
    mix.layout = matrix.layout;
    return mix;
}

// The parser bounds each input by the full-band waveform count. Each
// codec supplies those signals in its declared matrix row order.
inline void append_rem(SceneElement& element, const DtsUhdRem& rem, std::span<const SignalId> full_band,
                       unsigned tick, unsigned period, double gain, bool fallback = false) {
    for (const auto& matrix : rem.matrices) {
        auto& mix = add_mix(element, matrix, tick, period, fallback);
        mix.terms.reserve(matrix.terms.size());
        for (const auto& term : matrix.terms)
            mix.terms.push_back({full_band[term.input], term.output, term.coefficient * gain});
    }
}

} // namespace ooa::dts
