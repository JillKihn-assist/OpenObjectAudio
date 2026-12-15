// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ooa::dts {

// One primary channel, one Q23 sample per subband for every 32 Q23 PCM samples.
class CoreSynthesis {
public:
    void synthesize(std::span<const std::int32_t, 32> bands, bool perfect,
                    std::span<std::int32_t, 32> pcm) noexcept;

private:
    struct Phase {
        std::array<std::int32_t, 16> difference, sum;
    };
    std::array<Phase, 16> history_{};
    std::array<std::int32_t, 32> pending_{};
    std::size_t cursor_{};
};

} // namespace ooa::dts
