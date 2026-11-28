// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/joc_reconstruction.hpp>

namespace ooa::detail {

// OOA 48 kHz phase profile. Band-zero coefficients fit the OOA QMF impulse
// bases to exp(-i theta), theta = pi/2 * sin(pi/2 * min(f/75.28 Hz, 1)).
// The transition frequency comes from ICLForge's known-stem 7.1.4 fixture.
// tools/design_joc_phase.py reproduces the symmetric 21-slot fit. The
// original own_taps.tsv SHA-256 is
// 5f2d7c076ff7dc0454830bb863353b4b189734cbb4e9861649428b1b0e24f96d.
class JocPhase48k {
public:
    static constexpr std::size_t center = 10;

    explicit JocPhase48k(std::size_t channels) : delayed_(channels) {}

    // At physical hop t all columns are centered on k=t-10, before M[t].
    // Value-initialized delay lines supply zero analysis before the epoch.
    void process(std::span<JocQmfSlot> channels) noexcept {
        for (std::size_t ch = 0; ch < channels.size(); ++ch) {
            auto& slot = channels[ch];
            const auto current_low = slot[0];
            slot.swap(delayed_[ch][slot_index_]);
            if (ch == 3 || ch == 4) { // Table 47 Ls, Rs.
                auto& history = surround_low_[ch - 3];
                history[low_index_] = current_low;
                const auto sample = [&](std::size_t age) {
                    return history[(low_index_ + history.size() - age) % history.size()];
                };
                slot[0] = taps_[0] * sample(center);
                for (std::size_t d = 1; d <= center; ++d)
                    slot[0] += taps_[d] * (sample(center - d) + sample(center + d));
                for (auto& band : std::span(slot).subspan(1))
                    band = {band.imag(), -band.real()};
            }
        }
        slot_index_ = (slot_index_ + 1) % center;
        low_index_ = (low_index_ + 1) % surround_low_[0].size();
    }

private:
    using Complex = std::complex<double>;
    static constexpr std::array<Complex, center + 1> taps_{{
        {0.09475029361238192, -1.196151944176414},
        {0.09247481049233799, -0.1835491307736825},
        {0.08592314165631697, -0.1511781304107111},
        {0.07585015879219176, -0.1113050445337119},
        {0.06339763500016789, -0.07506083412109764},
        {0.04986622133393463, -0.04756099289720962},
        {0.03659077615324227, -0.02875094847435663},
        {0.02462915332158655, -0.01645923760506803},
        {0.01484218843870894, -0.008773879655268872},
        {0.007468491148489557, -0.004102009831742002},
        {0.00271025295612905, -0.001625664210271}
    }};
    std::vector<std::array<JocQmfSlot, center>> delayed_;
    std::array<std::array<Complex, 2 * center + 1>, 2> surround_low_{};
    std::size_t slot_index_{}, low_index_{};
};

} // namespace ooa::detail
