// SPDX-License-Identifier: Apache-2.0
#include "mix_levels.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ooa::detail {
namespace {

// TS 103 491 Figure 7-1 measures each knee from the corresponding
// unity-gain boundary. OOA extends the first slope for a zero second
// ratio, whose reciprocal is undefined in the published figure.
double compression_db(const std::array<double, 7>& curve, double relative_db) noexcept {
    const auto& [down, first, second, knee, up, ratio, width] = curve;
    if (relative_db < up) return std::max(relative_db - up, width) * (1 / ratio - 1);
    if (relative_db <= down) return 0;
    const auto distance = relative_db - down;
    return std::min(distance, knee) * (1 / first - 1) +
           std::max(0.0, distance - knee) * (1 / (second != 0 ? second : first) - 1);
}

struct Detector {
    double fast_attack{1}, slow_attack{1}, fast_release{1}, slow_release{1};
    double rise{1}, fall{1};

    double step(double prior, double peak) const noexcept {
        const auto alpha = peak > prior
            ? (peak > rise * prior ? fast_attack : slow_attack)
            : (peak < fall * prior ? fast_release : slow_release);
        return std::lerp(prior, peak, alpha);
    }
};

Detector detector(const std::array<double, 6>& values, unsigned rate) noexcept {
    const auto coefficient = [rate](double ms) {
        return ms == 0 ? 1.0 : -std::expm1(-1000.0 / (rate * ms));
    };
    const auto& [a, b, c, d, rise, fall] = values;
    return {coefficient(a), coefficient(b), coefficient(c), coefficient(d), rise, fall};
}

} // namespace

bool MixLevels::apply(RenderedAudio& audio) noexcept {
    // Authored layout gains have already been applied. Only the output
    // multiplier includes the target offset, so it cannot drive the detector.
    if (!curve && normalization_db == 0) return true;
    const auto filter = smoothing ? detector(*smoothing, audio.info.sample_rate) : Detector{};
    double gain = std::pow(10.0, normalization_db / 20);
    for (unsigned i = 0; i < audio.info.sample_count; ++i) {
        if (curve) {
            double peak = 0;
            for (const auto& plane : audio.planes)
                peak = std::max(peak, std::abs(static_cast<double>(plane[i])));
            const auto input = peak * peak;
            power = power ? filter.step(*power, input) : input;
            const auto level = *power > 0 ? 10 * std::log10(*power) - reference_db
                                           : -std::numeric_limits<double>::infinity();
            const auto change = compression_db(*curve, level);
            min_db = i ? std::min(min_db, change) : change;
            max_db = i ? std::max(max_db, change) : change;
            gain = std::pow(10.0, (normalization_db + change) / 20);
        }
        for (auto& plane : audio.planes) {
            const auto value = plane[i] * gain;
            if (!(std::abs(value) <= std::numeric_limits<float>::max())) return false;
            plane[i] = static_cast<float>(value);
        }
    }
    return true;
}

} // namespace ooa::detail
