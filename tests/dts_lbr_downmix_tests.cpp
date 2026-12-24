// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/lbr_downmix.hpp"

#include <stdexcept>
#include <string>
#include <vector>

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

void coefficients() {
    // Fixed MSB-first ECS, 4+4 contributor bits, four 6-bit gains, 1+3*5 scale bits. Seven full-band channels plus LFE, three scales.
    constexpr Initialization surround{.groups = 0x4f, .flags = 0x56};
    constexpr std::uint8_t wire[]{0x56, 0x1c, 0xd0, 0x40, 0x9c, 0x2d};
    const auto mix = read_downmix_coefficients(wire, surround);
    CHECK(mix.contributor_a == 5 && mix.contributor_b == 6 && mix.has_contributor_b);
    CHECK((mix.contribution == std::array<unsigned, 4>{7, 13, 1, 0}));
    CHECK(mix.per_channel && (mix.scaling == std::vector<unsigned>{7, 1, 13}));

    // B=7 lies on opposite sides of the limit for 7.0 and 7.1.
    constexpr Initialization no_lfe{.groups = 0x47, .flags = 0x54};
    constexpr std::uint8_t shared_wire[]{0x07, 0, 0, 0, 12};
    CHECK(read_downmix_coefficients(shared_wire, surround).has_contributor_b);
    const auto shared = read_downmix_coefficients(shared_wire, no_lfe);
    CHECK(!shared.has_contributor_b);
    CHECK(!shared.per_channel && (shared.scaling == std::vector<unsigned>{3, 3, 3}));

    const auto reject = [](std::initializer_list<std::uint8_t> data, std::string_view expected,
                            unsigned groups = 0x4f) {
        try {
            (void)read_downmix_coefficients(data, {.groups = groups, .flags = 0x56});
        } catch (std::string_view reason) {
            if (reason == expected) return;
            throw std::runtime_error(std::string(reason));
        }
        throw std::runtime_error("accepted invalid downmix coefficients");
    };
    reject({0x80, 0, 0, 0, 0}, "invalid_dts_lbr_downmix_contributor");
    reject({0, 0xf8, 0, 0, 0}, "invalid_dts_lbr_downmix_contribution");
    reject({0, 0, 0, 0x3f, 0}, "invalid_dts_lbr_downmix_contribution"); // Fourth code 63.
    reject({0, 0, 0, 0, 0x01}, "invalid_dts_lbr_downmix_padding");
    reject({0, 0, 0, 0, 0, 0}, "invalid_dts_lbr_downmix_padding");
    reject({0, 0, 0, 0, 0x80}, "truncated_dts_lbr_downmix_coefficients");
    reject({0, 0, 0, 0, 0}, "unsupported_dts_lbr_downmix_channels", 0x0e);
    reject({0, 0, 0, 0, 0}, "unsupported_dts_lbr_downmix_channels", 0x104f);

    // Table 9-57, and Table 9-56 for the 5-bit scales.
    CHECK(downmix_gain_db(0) == -200 && downmix_gain_db(1) == 0 && downmix_gain_db(8) == -3.5);
    CHECK(downmix_gain_db(31) == -15 && downmix_gain_db(32) == -15.5 && downmix_gain_db(41) == -20);
    CHECK(downmix_gain_db(42) == -21 && downmix_gain_db(56) == -35 && downmix_gain_db(61) == -40);
}
} // namespace

int main() {
    selectors();
    boundaries();
    coefficients();
}
