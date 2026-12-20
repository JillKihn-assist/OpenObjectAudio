// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <complex>

namespace ooa::ac4 {

// One instance per signalled decorrelator. Each call replaces the
// pre-matrix input u with the ducked output y for one QMF time slot.
class AjocDecorr {
public:
    void process(unsigned index, std::array<std::complex<double>, 64>& bands) noexcept;

private:
    struct Envelope {
        double peak{}, smooth{}, difference{};
        double gain(double energy) noexcept;
    };
    // Part 1 Table 198. Delay + IIR order is 14 in all three regions.
    std::array<std::array<std::complex<double>, 14>, 64> history_{};
    std::array<Envelope, 15> envelopes_{};
};

} // namespace ooa::ac4
