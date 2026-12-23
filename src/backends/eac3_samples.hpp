// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <random>
#include <span>

namespace ooa::eac3 {

// Slot 0 is the coupling channel. Individual channels begin at 1, with LFE
// last if present. A 16-bit mantissa of 0x4000 at exponent zero gives 1.0f.
using Spectrum = std::array<std::array<float, 256>, 7>;

// A separate additive lagged Fibonacci stream per coded source. Lags 55
// and 24 provide the numerical convention used by the comparison decoder.
class Noise {
public:
    Noise() noexcept {
        std::mt19937 initial;
        for (auto& word : state_) word = static_cast<std::uint32_t>(initial());
    }
    void seed(std::span<const std::uint8_t> frame) noexcept;
    [[nodiscard]] std::uint32_t next() noexcept {
        const auto sample = state_[(index_ + 9) % 64] + state_[(index_ + 40) % 64];
        state_[index_] = sample;
        index_ = (index_ + 1) % 64;
        return sample;
    }
private:
    std::array<std::uint32_t, 64> state_{};
    unsigned index_{};
};

} // namespace ooa::eac3
