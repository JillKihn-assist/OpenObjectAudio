// SPDX-License-Identifier: Apache-2.0
#include "ajoc_decorr.hpp"
#include "../qmf_bands.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>

namespace ooa::ac4 {
namespace {
using Sample = std::complex<double>;

// Part 1 §5.7.7.4.2, Pseudocode 111. The first M states implement a
// transposed direct form II with b[i] = a[M-i] and a[0] = 1. The rest
// hold the 7, 10 or 12 input slots preceding the all-pass filter.
template<std::size_t N>
Sample allpass(Sample input, std::array<Sample, 14>& state, const double (&a)[N]) noexcept {
    constexpr auto order = N - 1;
    const auto delayed = state[order];
    std::move(state.begin() + N, state.end(), state.begin() + order);
    state.back() = input;

    const auto y = a[order] * delayed + state[0];
    for (std::size_t i = 1; i < order; ++i)
        state[i - 1] = state[i] + a[order - i] * delayed - a[i] * y;
    state[order - 1] = delayed - a[order] * y;
    return y;
}
} // namespace

double AjocDecorr::Envelope::gain(double energy) noexcept {
    // Part 1 §5.7.7.4.3, Pseudocode 112.
    peak = std::max(0.76592833836465 * peak, energy);
    smooth = 0.75 * smooth + 0.25 * energy;
    difference = 0.75 * difference + 0.25 * (peak - energy);
    return 1.5 * difference > smooth ? smooth / (1.5 * (difference + 1e-9)) : 1.0;
}

void AjocDecorr::process(unsigned index, std::array<Sample, 64>& bands) noexcept {
    // Part 2 §5.7.3.5 cycles D0, D2, D1 in bitstream index order.
    constexpr unsigned filters[]{0, 2, 1};
    const auto d = filters[index % 3];
    // Part 1 Table 197 and Pseudocodes 113–114 use the 15-band input
    // energy regardless of each object's matrix resolution. Apply gain
    // after filtering so attenuation stays out of the IIR feedback.
    const auto starts = band_starts(envelopes_.size());
    for (std::size_t pb = 0; pb < starts.size(); ++pb) {
        const auto first = static_cast<std::size_t>(starts[pb]);
        const auto end = pb + 1 < starts.size() ? static_cast<std::size_t>(starts[pb + 1]) : bands.size();
        double energy{};
        for (auto sb = first; sb < end; ++sb) energy += std::norm(bands[sb]);
        const auto gain = envelopes_[pb].gain(energy);
        for (auto sb = first; sb < end; ++sb) {
            auto& x = bands[sb];
            auto& state = history_[sb];
            if (sb < 7) x = allpass(x, state, ajoc::decorr_k0[d]);
            else if (sb < 23) x = allpass(x, state, ajoc::decorr_k1[d]);
            else x = allpass(x, state, ajoc::decorr_k2[d]);
            x *= gain;
        }
    }
}

} // namespace ooa::ac4
