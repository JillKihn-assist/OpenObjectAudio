// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <span>

namespace ooa::dts::lbr {

// One channel, one sample rate. Each AU carries 32 successive WavSyn spectra
// and 128 time samples per residual band. Empty inputs still advance the tails.
class Synthesis {
public:
    void process(std::span<const float> tones, std::span<const float> residual,
                 std::span<float> pcm);

private:
    std::array<std::array<float, 4>, 32> history_{};
    std::array<double, 64> overlap_{};
};

} // namespace ooa::dts::lbr
