// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/mix_levels.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using ooa::detail::MixLevels;
using ooa::RenderedAudio;

void check(bool pass, int line) {
    if (!pass) throw std::runtime_error("Mixed levels test at line " + std::to_string(line));
}
#define CHECK(expr) check((expr), __LINE__)

// Explicit word 5020. Its four breakpoints are -35, -10, +2.5 and
// +7.5 dB relative to the programme measurement (TS 103 491 Fig. 7-1).
constexpr std::array curve{2.5, 4.0, 8.0, 5.0, -10.0, 8.0, -25.0};

RenderedAudio block(unsigned count, unsigned rate = 48000, unsigned channels = 1) {
    RenderedAudio audio{};
    audio.info.sample_rate = rate;
    audio.info.sample_count = count;
    audio.planes.resize(channels, std::vector<float>(count));
    return audio;
}

void linked_curve() {
    struct Point { double input_db, change_db; };
    constexpr Point points[]{
        {-40, 21.875}, {-35, 21.875}, {-20, 8.75}, {-10, 0}, {0, 0},
        {2.5, 0}, {6, -2.625}, {7.5, -3.75}, {15.5, -10.75},
    };
    // Rotate the dominant channel. The negative peak sets the gain of
    // both quieter feeds, independently of the +3 dB target adjustment.
    auto audio = block(std::size(points), 48000, 3);
    for (unsigned i = 0; i < std::size(points); ++i) {
        const auto peak = static_cast<float>(std::pow(10.0, (points[i].input_db - 24) / 20));
        audio.planes[i % 3][i] = -peak;
        audio.planes[(i + 1) % 3][i] = peak / 2;
        audio.planes[(i + 2) % 3][i] = peak / 8;
    }
    const auto input = audio.planes;
    MixLevels levels{.reference_db = -24, .normalization_db = 3, .curve = curve};
    CHECK(levels.apply(audio));
    CHECK(std::abs(levels.min_db + 10.75) < 1e-6 && std::abs(levels.max_db - 21.875) < 1e-6);
    for (unsigned i = 0; i < std::size(points); ++i)
        for (unsigned c = 0; c < 3; ++c) {
            const double gain = static_cast<double>(audio.planes[c][i]) / input[c][i];
            CHECK(std::abs(20 * std::log10(gain) - (3 + points[i].change_db)) < 2e-6);
        }
}

void gain_limits() {
    MixLevels scalar{.normalization_db = 20 * std::log10(2.0)};
    auto audio = block(1);
    audio.planes[0][0] = -0.75f;
    CHECK(scalar.apply(audio) && audio.planes[0][0] == -1.5f);
    CHECK(!scalar.power && scalar.min_db == 0 && scalar.max_db == 0);
    audio.planes[0][0] = std::numeric_limits<float>::max();
    CHECK(!scalar.apply(audio));

    // A zero second ratio extends the first slope. At zero knee width
    // a nonzero second ratio takes effect immediately at the null end.
    struct Case { double second, width, change; };
    for (const auto& [second, width, change] :
         {Case{0, 5, -16.125}, Case{0, 0, -16.125}, Case{8, 0, -18.8125}}) {
        MixLevels levels{.reference_db = -24, .curve = curve};
        (*levels.curve)[2] = second;
        (*levels.curve)[3] = width;
        levels.smoothing = {0, 0, 0, 0, 1000, 0.001};
        audio.planes[0][0] = 1;
        CHECK(levels.apply(audio) && levels.min_db == change && levels.max_db == change);
        CHECK(std::abs(audio.planes[0][0] - std::pow(10.0, change / 20)) < 1e-7);
        auto silence = block(4);
        CHECK(levels.apply(silence) && levels.power == 0);
        CHECK(levels.min_db == 21.875 && levels.max_db == 21.875);
        for (auto sample : silence.planes.front()) CHECK(sample == 0);
    }
}

void detector() {
    MixLevels base{.reference_db = -24, .curve = curve};
    base.smoothing = {1, 10, 5, 20, 100, 0.01};
    // Exactly representable amplitudes with a 100:1 power ratio put
    // both attack and release on the slow side of the strict threshold.
    constexpr float low = 0.0625f, high = 0.625f;
    struct Step { float start, end; double ms; };
    constexpr Step steps[]{
        {low, high, 10}, {low, 0.75f, 1}, {high, low, 20}, {high, 0.03125f, 5},
    };
    for (const auto& [start, end, ms] : steps) {
        auto levels = base;
        auto audio = block(2);
        audio.planes[0] = {start, end};
        CHECK(levels.apply(audio) && levels.power);
        const double expected = end * end + (start * start - end * end) * std::exp(-1 / (48 * ms));
        CHECK(std::abs(*levels.power - expected) < 1e-14);
    }

    // Keep the step inside the slow-attack region for exactly 10 ms.
    // The closed-form endpoint is one time constant from the first sample.
    for (auto rate : {44100u, 48000u, 96000u}) {
        const unsigned n = rate / 100;
        auto whole = block(n + 1, rate);
        std::ranges::fill(whole.planes[0], 0.5f);
        whole.planes[0][0] = 0.25f;
        auto single = base;
        CHECK(single.apply(whole) && single.power);
        CHECK(std::abs(*single.power - (0.25 - 0.1875 * std::exp(-1.0))) < 1e-13);
        // +16.577328 dB at the detector gives -11.692662 dB on the final slope.
        CHECK(std::abs(whole.planes[0].back() - 0.1301178564) < 1e-7);
        auto first = block(1, rate);
        first.planes[0][0] = 0.25f;
        auto rest = block(n, rate);
        std::ranges::fill(rest.planes[0], 0.5f);
        auto split = base;
        CHECK(split.apply(first) && split.power == 0.0625);
        CHECK(split.apply(rest) && split.power == single.power);
        CHECK(first.planes[0][0] == whole.planes[0][0]);
        CHECK(std::equal(rest.planes[0].begin(), rest.planes[0].end(), whole.planes[0].begin() + 1));
    }
}

} // namespace

int main() try {
    linked_curve();
    gain_limits();
    detector();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
