// SPDX-License-Identifier: Apache-2.0
#include "eac3_imdct.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <random>
#include <span>

namespace {
using std::numbers::pi;

// Generate the analysis window independently by integrating the I0 kernel.
std::array<double, 512> analysis_window() {
    std::array<double, 512> window{};
    double total = 0;
    for (unsigned n = 0; n <= 256; ++n) {
        const auto x = 5 * pi * std::sqrt(n * (256. - n)) / 128;
        for (int j = 0; j < 48; ++j)
            total += std::exp(x * std::cos(pi * (j + .5) / 48));
        window[n] = total;
    }
    for (std::size_t n = 0; n < 256; ++n)
        window[511 - n] = window[n] = std::sqrt(window[n] / total);
    return window;
}

// Direct forward projection from TS 102 366 §7.2.3.2, in Q14 units.
std::array<float, 256> analyse(std::span<const double, 512> input, bool switched) {
    static const auto window = analysis_window();
    const auto count = switched ? 2u : 1u;
    const auto length = 512 / count;
    std::array<float, 256> coefficients;
    for (unsigned part = 0; part < count; ++part) {
        const auto shift = switched ? 128 * part : 128;
        for (unsigned k = 0; k < length / 2; ++k) {
            double sum = 0;
            for (unsigned n = 0; n < length; ++n) {
                const auto i = part * length + n;
                sum += input[i] * window[i] * std::cos(pi * (2 * k + 1) * (n + .5 + shift) / length);
            }
            coefficients[count * k + part] = static_cast<float>(-4 * sum / length);
        }
    }
    return coefficients;
}
} // namespace

int main() {
    // All four transitions, including an overlap across the sixth block.
    constexpr std::array modes{false, false, true, true, false, true, false, false};
    std::array<double, 256 * (modes.size() + 1)> signal{};
    std::minstd_rand noise(793);
    for (std::size_t n = 256; n < signal.size() - 512; ++n)
        signal[n] = 1.8 * (static_cast<double>(noise()) / noise.max() - .5);

    ooa::eac3::Imdct synthesis;
    for (std::size_t block = 0; block < modes.size(); ++block) {
        const auto offset = block * 256;
        const auto coefficients = analyse(std::span{signal}.subspan(offset).first<512>(), modes[block]);
        std::array<float, 256> pcm;
        synthesis.process(coefficients, modes[block], pcm);
        for (std::size_t n = 0; n < pcm.size(); ++n) {
            const double expected = signal[offset + n];
            if (std::abs(pcm[n] - expected) <= 2e-7) continue;
            std::fprintf(stderr, "Block %zu sample %zu: %.9g, expected %.9g\n", block, n, pcm[n], expected);
            return 1;
        }
    }
}
