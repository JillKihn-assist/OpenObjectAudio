// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/xll_synthesis.hpp"

#include <array>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {
using ooa::dts::xll::synthesize;
using Sample = std::int32_t;
using History = std::array<Sample, 7>;
using Output = std::array<Sample, 32>;

// Integer output of self-authored 24-bit XLL impulses decoded by FFmpeg
// 9.1 with +bitexact. Each band has an eight-pair impulse response.
void impulse(Sample low, Sample high, const History& history, const Output& expected) {
    std::array<Sample, 16> a{low}, b{high};
    Output output{};
    synthesize(a, b, history, output);
    if (output != expected) throw std::runtime_error("XLL two-band impulse response");
}

void overflow() {
    std::array<Sample, 16> low{}, high{};
    low.fill(std::numeric_limits<Sample>::max());
    Output output{};
    try {
        synthesize(low, high, History{}, output);
    } catch (std::string_view) {
        return;
    }
    throw std::runtime_error("XLL synthesis narrowed an out-of-range sample");
}
} // namespace

int main() {
    impulse(1 << 20, 0, {},
            {-609, 2862, -1505, -13518, 19698, 31899, -76066, -48393,
             191646, 61732, -389645, -156877, 721649, 1046855, 583293, 124127});
    impulse(0, 1 << 20, {},
            {62064, -291646, 523428, -360826, -78438, 194822, 30866, -95824,
             -24195, 38034, 15951, -9848, -6758, 753, 1431, 304});
    // Invert the last two phases to select a half step in the final lift.
    // The seven transmitted states cancel the remainder of the response.
    impulse(-5756, 2346477, {3410226, -3407725, 1407141, -719580, 363765, -156134, 48522},
            {4194304, -3325657});
    overflow();
}
