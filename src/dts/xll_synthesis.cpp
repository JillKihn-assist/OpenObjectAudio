// SPDX-License-Identifier: Apache-2.0
#include "xll_synthesis.hpp"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

namespace ooa::dts::xll {
namespace {
using Wide = std::int64_t;

// Q23 shears recovered from independent band and history impulses. Each
// rotation delays its first output by one sample on the half-rate clock.
struct Rotation {
    int tangent_half, sine;
};
constexpr std::array<Rotation, 7> rotations{{
    {20577, 41153}, {-122631, -245210}, {393647, 785564}, {-904476, -1788164},
    {1696305, 3259333}, {-2825313, -5074941}, {4430736, 6928550},
}};

Wide multiply(Wide sample, int coefficient) {
    return (sample * coefficient + (Wide{1} << 22)) >> 23;
}
} // namespace

void synthesize(std::span<const std::int32_t> low, std::span<const std::int32_t> high,
                std::span<const std::int32_t, 7> history, std::span<std::int32_t> output) {
    std::array<Wide, rotations.size()> delay;
    std::reverse_copy(history.begin(), history.end(), delay.begin());
    for (std::size_t i = 0; i < low.size(); ++i) {
        // Reversible normalization. Keep the high-band polarity and the
        // rounding of each shear, including negative half steps.
        const auto u = low[i] - multiply(high[i], 1737338);
        const auto v = high[i] - multiply(u, -11863284);
        auto odd = u - multiply(v, 5931642);
        auto even = v + odd;
        for (std::size_t j = 0; j < rotations.size(); ++j) {
            const auto [t, s] = rotations[j];
            even -= multiply(odd, t);
            odd += multiply(even, s);
            even -= multiply(odd, t);
            std::swap(even, delay[j]);
        }

        // The final rotation uses four lifts and emits both phases directly.
        even -= multiply(odd, 1597295);
        odd += even;
        even -= multiply(odd, 183725);
        odd -= multiply(even, 6791313);
        if (!std::in_range<std::int32_t>(even) || !std::in_range<std::int32_t>(odd))
            throw std::string_view("dts_xll_overflow");
        output[2 * i] = static_cast<std::int32_t>(even);
        output[2 * i + 1] = static_cast<std::int32_t>(odd);
    }
}

} // namespace ooa::dts::xll
