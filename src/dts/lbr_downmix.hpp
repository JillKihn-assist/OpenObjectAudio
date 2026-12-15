// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_bits.hpp"

#include <vector>

namespace ooa::dts::lbr {

// The encoded front pair carries the stereo mix. The remaining full-band
// signals can borrow one of its residuals for each 32-sample interval.
class StereoDownmix {
public:
    using Sources = std::array<unsigned, 4>; // 0 local, 1 left, 2 right.

    StereoDownmix(Bytes ecs, unsigned channels, unsigned bands);
    [[nodiscard]] Sources sources(unsigned channel, unsigned band) const noexcept;

private:
    unsigned begin_{}, end_{};
    std::vector<Sources> grid_;
};

} // namespace ooa::dts::lbr
