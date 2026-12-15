// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <span>

namespace ooa::dts::lbr {

// One channel. The 32 WavSyn spectra and 128 samples per residual band
// use the coded bandwidth. PCM uses the original sampling frequency.
class Synthesis {
public:
    void process(std::span<const float> tones, std::span<const float> residual,
                 std::span<float> pcm);

private:
    std::array<std::array<float, 4>, 32> history_{};
    std::array<double, 96> overlap_{};
};

} // namespace ooa::dts::lbr
