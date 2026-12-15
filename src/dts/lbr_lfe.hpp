// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_bits.hpp"

#include <array>

namespace ooa::dts::lbr {

class Lfe {
public:
    // One 16- or 24-bit source frame. The ADPCM predictor restarts at each
    // chunk, while interpolation retains one ratio for the programme.
    void decode(Bytes chunk, unsigned bits, std::span<float> pcm);

private:
    unsigned factor_{};
    std::array<std::array<double, 2>, 5> history_{};
};

} // namespace ooa::dts::lbr
