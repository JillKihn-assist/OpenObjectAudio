// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ooa::dts {

template<std::size_t Bands>
class CoreSynthesisHistory {
public:
    void filter(const std::array<std::int32_t, Bands>& modulated,
                const std::array<std::int32_t, 16 * Bands>& taps, unsigned fractional_bits,
                std::span<std::int32_t, Bands> pcm) noexcept;

private:
    struct Phase {
        std::array<std::int32_t, Bands / 2> difference, sum;
    };
    std::array<Phase, 16> history_{};
    std::array<std::int32_t, Bands> pending_{};
    std::size_t cursor_{};
};

// One primary channel, one Q23 sample per subband at each synthesis step.
class CoreSynthesis {
public:
    void synthesize(std::span<const std::int32_t, 32> bands, bool perfect,
                    std::span<std::int32_t, 32> pcm) noexcept;

private:
    CoreSynthesisHistory<32> history_;
};

class CoreSynthesis96 {
public:
    void synthesize(std::span<const std::int32_t, 64> bands,
                    std::span<std::int32_t, 64> pcm) noexcept;

private:
    CoreSynthesisHistory<64> history_;
};

} // namespace ooa::dts
