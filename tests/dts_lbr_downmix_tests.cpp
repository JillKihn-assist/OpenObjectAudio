// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/lbr_downmix.hpp"

#include <stdexcept>

namespace {
using namespace ooa::dts::lbr;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void selectors() {
    // Five original signals after the embedded stereo pair. Fixed wire
    // vector with 93 payload bits, startSB=5 and endSB=8 (exclusive).
    constexpr std::uint8_t wire[]{0x05, 0x44, 0xa6, 0xc1, 0x00, 0x17,
                                  0x2c, 0xdd, 0x00, 0xf0, 0x34, 0x18};
    constexpr std::string_view selections[]{
        "L.R..LR.....", "R........RLL", "....R.L.LRLR", "............", "RR..LR.....R"
    };
    for (unsigned bands : {8u, 16u, 32u}) {
        const StereoDownmix mix(wire, 7, bands);
        for (unsigned ch = 0; ch < 7; ++ch) {
            for (unsigned band = 0; band < bands; ++band) {
                const auto selectors = mix.sources(ch, band);
                for (unsigned quarter = 0; quarter < 4; ++quarter) {
                    char source = '.';
                    if (ch >= 2 && band >= 5 && band < 8)
                        source = selections[ch - 2][4 * (band - 5) + quarter];
                    CHECK(selectors[quarter] == (source == 'L' ? 1u : source == 'R' ? 2u : 0u));
                }
            }
        }
    }
}

void boundaries() {
    const auto reject = [](std::initializer_list<std::uint8_t> data, unsigned bands = 8) {
        try {
            StereoDownmix map(data, 3, bands);
        } catch (std::string_view) {
            return;
        }
        throw std::runtime_error("accepted invalid ECS map");
    };
    reject({0x80});                   // Incomplete endSB.
    reject({0x04, 0x01});             // startSB=4, endSB=2.
    reject({0x1f, 0x10, 0x02});       // Band 31 in an eight-band stream.
    reject({0x80, 0x80});             // Missing left/right selector.
    reject({0x03, 0x02, 0x80});       // Nonzero tail after four local quarters.
    reject({0x03, 0x02, 0x00, 0x00}); // Beyond byte alignment.

    constexpr std::uint8_t high[]{0x1f, 0x10, 0x02};
    const StereoDownmix mix(high, 3, 32);
    CHECK((mix.sources(2, 31) == StereoDownmix::Sources{0, 0, 0, 1}));
    CHECK(mix.sources(1, 31) == StereoDownmix::Sources{});
    CHECK(mix.sources(2, 30) == StereoDownmix::Sources{});
    CHECK(StereoDownmix({}, 1, 32).sources(0, 0) == StereoDownmix::Sources{});
}
} // namespace

int main() {
    selectors();
    boundaries();
}
