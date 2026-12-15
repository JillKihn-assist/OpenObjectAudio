// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core_lfe.hpp"

#include <ooa_dts_tables.hpp>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa::dts;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void check_lfe(unsigned mode, unsigned spacing, const std::array<double, 512>& filter,
               std::int32_t impulse_peak) {
    constexpr unsigned frames = 8, samples = 512;
    const auto count = samples / spacing;
    std::vector<std::int32_t> input(frames * count);

    // A half-scale impulse in the final slot peaks in the next frame.
    // Follow with alternating signs, then both saturation limits and silence.
    input[count - 1] = 1 << 22;
    for (unsigned i = 2 * count; i < 3 * count; ++i)
        input[i] = i % 2 ? -157083 : 157082;
    std::fill_n(input.begin() + 3 * count, 2 * count, 8388607);
    std::fill_n(input.begin() + 5 * count, 2 * count, -8388608);

    CoreLfe synth;
    std::array<std::int32_t, frames * samples> pcm{};
    for (unsigned i = 0; i < frames; ++i)
        synth.synthesize(std::span(input).subspan(i * count, count), mode,
                         std::span(pcm).subspan(i * samples, samples));
    CHECK(pcm[samples - spacing + 255] == impulse_peak);
    CHECK(pcm[samples - spacing + 256] == impulse_peak);

    // Direct convolution of the entire stream, independent of frame boundaries.
    std::array<double, frames * samples + 512> reference{};
    for (unsigned i = 0; i < input.size(); ++i)
        for (unsigned j = 0; j < filter.size(); ++j)
            reference[i * spacing + j] += input[i] * filter[j];
    for (unsigned i = 0; i < pcm.size(); ++i)
        CHECK(pcm[i] == static_cast<std::int32_t>(std::clamp(reference[i], -8388608.0, 8388607.0)));
}
} // namespace

int main() {
    check_lfe(1, 128, ooa::dts::tables::lfe128, 2877437);
    check_lfe(2, 64, ooa::dts::tables::lfe64, 1438721);
}
