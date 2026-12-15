// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_bits.hpp"

#include <vector>

namespace ooa::dts::lbr {

class Tones {
public:
    // One programme. Each channel contains 32 consecutive MDCT spectra.
    void decode(const Chunks& chunks, unsigned channels, std::span<float> output, Mix mix = Mix::original);

private:
    std::vector<float> tail_;
};

} // namespace ooa::dts::lbr
