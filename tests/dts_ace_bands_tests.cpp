// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_stream.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::dts::ace;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Stream stereo(unsigned mode) {
    Stream s;
    s.channels = s.active = 2;
    s.coded_bands = 1;
    s.blocks.fill(1);
    s.stereo.fill(mode);
    return s;
}

unsigned decode(Stream& stream, std::string_view code) {
    std::array<std::uint8_t, 8> data{};
    const auto skip = static_cast<unsigned>(8 * data.size() - code.size());
    for (unsigned i = 0; i < code.size(); ++i) {
        const auto pos = skip + i;
        if (code[i] == '1') data[pos / 8] |= 0x80u >> (pos % 8);
    }
    Bits bits(data);
    bits.skip(skip);
    read_bands(bits, stream);
    return bits.left();
}

void pulse(const Plane& plane, unsigned bin, float sign) {
    Plane expected{};
    expected[bin] = sign;
    CHECK(plane == expected);
}

void single_channel() {
    // Four available bits allow one pulse. Three index bits select bin 5.
    for (unsigned channel : {0u, 1u}) {
        auto s = stereo(0);
        s.active = 1;
        s.first = channel;
        s.coding_mode = 2 + channel;
        s.alloc[0] = 4;
        CHECK(decode(s, "1011") == 0);
        pulse(s.spectra[channel], 5, -1);
        CHECK(s.spectra[1 - channel] == Plane{});
    }

    // Join two time slots within an eight-bin mono band. The second
    // slot's first sample maps to opposite-signed frequency bins.
    Stream mono;
    mono.blocks.fill(1);
    mono.blocks[0] = 2;
    mono.alloc[0] = 4;
    mono.coded_bands = 1;
    CHECK(decode(mono, "1000") == 0);
    CHECK(std::abs(mono.spectra[0][0] - std::numbers::sqrt2 / 2) < 1e-6);
    CHECK(mono.spectra[0][0] == -mono.spectra[0][1]);
}

void left_right() {
    // With 13 bits and N=8 the first unsigned pyramid has 36, 120 or
    // 330 entries. Index zero takes 5, 6 or 8 bits. The sign follows it.
    // The remaining hard limit admits a single pulse in the right channel.
    constexpr unsigned widths[]{6, 6, 5, 8, 5};
    for (unsigned mode = 0; mode < 5; ++mode) {
        for (bool louder_right : {false, true}) {
            auto s = stereo(2);
            s.lognorm[1][0] = louder_right ? 1 : 0;
            s.lr_mode[0] = mode;
            s.alloc[0] = 13;
            const unsigned width = !mode && louder_right ? 5 : widths[mode];
            auto code = std::string(width, '0') + "1" "0010";
            code.resize(13, '0');
            CHECK(decode(s, code) == 13 - width - 5);
            pulse(s.spectra[0], 0, -1);
            pulse(s.spectra[1], 1, 1);
        }
    }
    // Cross both LR region boundaries with isolated pulses. In the last
    // region the band is 32 bins wide; its one-pulse code needs six bits.
    for (unsigned band : {3u, 4u, 11u, 12u}) {
        auto s = stereo(2);
        s.lr_mode = {3, 4, 3};
        s.coded_bands = band + 1;
        const auto& config = tables::bands(s.rate);
        const auto n = static_cast<unsigned>(std::bit_width(config.size[band] - 1));
        s.alloc[band] = static_cast<int>(n + 1);
        CHECK(decode(s, std::string(n, '0') + "1") == 0);
        const unsigned channel = band == 4 || band == 11;
        pulse(s.spectra[channel], config.boundary[band], -1);
        CHECK(s.spectra[1 - channel] == Plane{});
    }
}

void mid_side() {
    for (bool mid : {false, true}) {
        // One-bit single-component decision, then a positive pulse at bin 2.
        auto s = stereo(1);
        s.alloc[0] = 5;
        CHECK(decode(s, mid ? "1" "0100" : "0" "0100") == 0);
        pulse(s.spectra[0], 2, 1);
        pulse(s.spectra[1], 2, mid ? 1 : -1);
    }

    // Q=4, partition index 2, equal norms. Mid and side occupy orthogonal
    // bins, so the opposite sign on the side pulse survives normalisation.
    auto s = stereo(3);
    s.alloc[0] = 12;
    CHECK(decode(s, "10" "000000" "0011") == 0);
    const double x = std::numbers::sqrt2 / 2;
    for (unsigned channel = 0; channel < 2; ++channel) {
        const auto& bins = s.spectra[channel];
        CHECK(std::abs(bins[0] - x) < 1e-6);
        CHECK(std::abs(bins[1] - (channel ? x : -x)) < 1e-6);
        CHECK(std::all_of(bins.begin() + 2, bins.end(), [](float v) { return v == 0; }));
    }

    // Q=6, index 2: the larger side quota comes first. Side carries
    // seven pulses at bin 0, mid two negative pulses at bin 7.
    auto tilted = stereo(3);
    tilted.alloc[0] = 24;
    CHECK(decode(tilted, "011" "000000000000" "1111111" "00") == 2);
    const double ratio = std::exp2(-1659. / 2048);
    const double side = 1 / std::hypot(1., ratio);
    CHECK(std::abs(tilted.spectra[0][0] - side) < 1e-6);
    CHECK(std::abs(tilted.spectra[0][7] + side * ratio) < 1e-6);
    CHECK(tilted.spectra[1][0] == -tilted.spectra[0][0]);
    CHECK(tilted.spectra[1][7] == tilted.spectra[0][7]);

    // The same Q=6 code for two 8-bin components uses seven dimensions
    // per normalized vector. A six-bit difference leaves 8 and 13 bits.
    // Side has five positive pulses in bin 0, mid three negative in bin 7.
    // All three experiments keep the outer M/S index in direct order.
    for (const auto mode : {Partition::component, Partition::centered, Partition::slot}) {
        auto component = stereo(3);
        component.options.partition = mode;
        component.alloc[0] = 24;
        CHECK(decode(component, "011" "0000000000" "11111111" "000") == 3);
        CHECK(component.spectra == tilted.spectra);
    }
}

void budget_carry() {
    for (bool highres : {false, true}) {
        Stream s;
        s.highres = highres;
        s.coded_bands = 3;
        s.alloc = {10, 4, 5};
        s.blocks.fill(1);
        // The first band spends 9 bits and high resolution reserves its
        // spare bit. The second spends 6. Only four *unreserved* bits can
        // fit the last pulse, so it survives only at normal resolution.
        CHECK(decode(s, "000000001" "000000" "1111") == (highres ? 4u : 0u));
        CHECK(s.saved[0] == int(highres) && s.saved[1] == 0 && s.saved[2] == int(highres));
        Plane expected{};
        expected[0] = -1;
        expected[8] = 1;
        if (!highres) expected[23] = -1;
        CHECK(s.spectra[0] == expected);
    }
    // One credit and one deficit of 31 both give a 10-bit first quota:
    // 4 + trunc(31*7/32) and 16 + trunc(-31*7/32), respectively.
    for (int balance : {-31, 31}) {
        Stream s;
        s.coded_bands = 5;
        s.blocks.fill(1);
        s.unallocated = balance;
        s.alloc = balance < 0 ? Bands<int>{16, 14, 13, 12, 11} : Bands<int>{4};
        decode(s, "000000001" + std::string(26, '0'));
        CHECK(s.spectra[0][0] == -1);
    }
}
} // namespace

int main() {
    single_channel();
    left_right();
    mid_side();
    budget_carry();
}
