// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <span>

namespace ooa::eac3 {

// One overlap history per coded channel, retained across syncframes.
class Imdct {
public:
    Imdct();

    // 0x4000 at exponent zero represents 1.0, including the headroom
    // compensation of TS 102 366 §6.9.4. Short spectra are interleaved.
    void process(std::span<const float, 256> coefficients, bool short_blocks,
                 std::span<float, 256> output) noexcept;

private:
    struct Plans;
    const Plans* plans_;
    std::array<double, 128> tail_{};
};

} // namespace ooa::eac3
