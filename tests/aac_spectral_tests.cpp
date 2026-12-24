// SPDX-License-Identifier: Apache-2.0
#include "../src/aac/spectral.hpp"
#include "fixtures/iamf_stream.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using iamf_fixture::Bits;
using ooa::BitReader;
using namespace ooa::aac;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

void append(Bits& b, std::string_view fields) {
    for (char bit : fields)
        if (bit != ' ') b.put(1, bit == '1');
}

Bits long_window(unsigned bands, unsigned gain = 100) {
    Bits b;
    b.put(8, gain);
    b.put(4, 0);
    b.put(6, bands);
    b.put(1, 0);
    return b;
}

Channel decode(const Bits& b, const Windows* common = nullptr, bool right = false, unsigned rate_index = 3) {
    BitReader bits(b.bytes);
    CHECK(bits.limit(b.used));
    Channel out;
    read_channel(bits, rate_index, common, right, out);
    CHECK(bits.remaining_bits() == 0);
    return out;
}

void rejects(const Bits& b, const Windows* common = nullptr, bool right = false) {
    try {
        decode(b, common, right);
    } catch (std::string_view) {
        return;
    }
    CHECK(false);
}

void codebooks() {
    // Each individual_channel_stream carries one four-line band at unit gain.
    struct Example {
        unsigned book;
        std::string_view payload;
        std::array<int, 4> quant;
    };
    constexpr Example examples[] = {
        {1, "111101110", {1, -1, 0, 1}},
        {2, "011011", {-1, 1, 0, 0}},
        {3, "11111111111010 101", {-2, 0, 2, -1}},
        {4, "1111101110 011", {2, -1, -2, 0}},
        {5, "11111111001 1011", {-4, 2, 0, -1}},
        {6, "101011 1111111010", {1, -2, 3, 4}},
        {7, "11111110110 1 11111111000 01", {-7, 0, 6, -5}},
        {8, "111111011 01 101111 1", {7, -5, -3, 0}},
        {9, "1111111100111 0 1111111110000 10", {12, 0, -10, 8}},
        {10, "111111111100 10 00111 1", {-12, 11, -1, 0}},
        {11, "00100 10 111111110 111111111111 10 00101 1110001110 1 0 0000", {-8191, 37, 0, -16}},
    };
    for (const auto& ex : examples) {
        auto b = long_window(1);
        b.put(4, ex.book);
        append(b, "00001 0 000"); // Section length, zero delta, no side tools.
        append(b, ex.payload);
        const auto out = decode(b);
        for (unsigned i = 0; i < 4; ++i) {
            const int q = ex.quant[i];
            const double expected = std::copysign(std::pow(std::abs(q), 4.0 / 3), q);
            CHECK(std::abs(out.spectrum[i] - expected) <= 1e-12 * std::max(1., std::abs(expected)));
        }
        CHECK(std::all_of(out.spectrum.begin() + 4, out.spectrum.end(), [](double x) { return x == 0; }));
        while (b.used) {
            --b.used;
            rejects(b);
        }
    }
}

void grouped_short_windows() {
    Bits b;
    append(b, "01100100 0 10 1 0010 1101111"); // 100, KBD, two bands, groups of 3 and 5.
    append(b, "0001 010 0001 010 0 111001 0 111000 000"); // 100,104,104,100.
    append(b, "10000 0 10001   0 10000 0");
    append(b, "0 10000 0 0 10001   10001 0 0 10000 0");
    const auto out = decode(b);
    CHECK(out.windows.kbd && out.windows.sequence == Sequence::eight_short);
    Spectrum expected{};
    expected[0] = 1;
    expected[128 + 4] = 2;
    expected[2 * 128] = -1;
    expected[3 * 128 + 4] = -1;
    expected[4 * 128] = 2;
    expected[6 * 128 + 4] = 1;
    expected[7 * 128] = -2;
    CHECK(out.spectrum == expected);
}

void independent_scales() {
    Bits info;
    append(info, "0 00 0 000110 0");
    BitReader bits(info.bytes);
    const auto common = read_windows(bits, 3);
    Bits b;
    b.put(8, 100);
    for (unsigned book : {13u, 1u, 14u, 13u, 15u, 1u}) {
        b.put(4, book);
        b.put(5, 1);
    }
    b.put(9, 260); // The first noise delta is PCM, relative to global_gain - 90.
    append(b, "111001 111000 111000 111001 111000 000 10000 10001");
    const auto out = decode(b, &common, true);
    constexpr int scales[]{14, 104, -4, 10, 0, 100};
    for (unsigned i = 0; i < 6; ++i) CHECK(out.bands[i].scale == scales[i]);
    Spectrum expected{};
    expected[4] = 2;
    expected[20] = -1;
    CHECK(out.spectrum == expected);
    rejects(b, &common, false);
}

void pulses() {
    auto b = long_window(2);
    append(b, "0000 00001 0101 00001 0"); // Zero band followed by HCB 5.
    append(b, "1 11 000001 00000 0111 00001 0111 00001 0010 00000 0110");
    append(b, "00 11000 0"); // (1,-1,0,0), last two pulses target the same zero.
    Spectrum expected{};
    expected[4] = 16;
    expected[5] = expected[6] = -16;
    CHECK(decode(b).spectrum == expected);
    b = long_window(1);
    append(b, "0000 00001 1 00 000000 00000 1111 00");
    CHECK(decode(b).spectrum == Spectrum{});
}

void section_limits() {
    constexpr unsigned longs[]{41, 41, 47, 49, 49, 51, 47, 47, 43, 43, 43, 40, 40};
    constexpr unsigned shorts[]{12, 12, 12, 14, 14, 14, 15, 15, 15, 15, 15, 15, 15};
    for (unsigned rate = 0; rate < 13; ++rate) {
        auto b = long_window(longs[rate]);
        append(b, "0000 11111");
        b.put(5, longs[rate] - 31);
        b.put(3, 0);
        CHECK(decode(b, nullptr, false, rate).windows.bands == longs[rate]);
        b = {};
        append(b, "01100100 0 10 0");
        b.put(4, shorts[rate]);
        b.put(7, 0); // Eight independent groups. A multiple of seven needs a zero terminator.
        for (unsigned g = 0; g < 8; ++g) {
            b.put(4, 0);
            for (unsigned len = shorts[rate]; len >= 7; len -= 7) b.put(3, 7);
            b.put(3, shorts[rate] % 7);
        }
        b.put(3, 0);
        CHECK(decode(b, nullptr, false, rate).windows.groups == 8);
    }
}

void invalid_data() {
    auto invalid = [](unsigned bands, std::string_view suffix, unsigned gain = 100) {
        auto b = long_window(bands, gain);
        append(b, suffix);
        // Include enough following bits to distinguish rejection from truncation.
        for (unsigned i = 0; i < 3; ++i) b.put(32, 0);
        rejects(b);
    };
    for (auto flags : {"1 00 0 000000 0", "0 00 0 000000 1"}) {
        Bits b;
        b.put(8, 100);
        append(b, flags);
        append(b, "000");
        rejects(b);
    }
    invalid(50, "0000 11111 10011");
    invalid(1, "1100 00001");
    invalid(1, "1111 00001");
    invalid(1, "0000 00000 0000 00001");
    invalid(1, "0000 00010");
    invalid(1, "0001 00001 100", 0);
    invalid(1, "0001 00001 1010", 255);
    invalid(0, "1 00 110001");
    invalid(0, "1 11 110000 11111 0001 11111 0001 11111 0001 11111 0001");
    invalid(0, "0 1 01 0 110010 00000");
    invalid(0, "0 1 01 0 000001 01101");
    invalid(0, "0 0 1");
    invalid(1, "1011 00001 0 000 111000010 0 1111111110");
    invalid(1, "1011 00001 0 1 00 000000 00000 0001 00 111000010 0 111111110 111111111111");
    Bits short_pulse;
    append(short_pulse, "01100100 0 10 0 0000 1111111 1 00 000000 00000 0010 00");
    rejects(short_pulse);
}

} // namespace

int main() {
    try {
        codebooks();
        grouped_short_windows();
        independent_scales();
        pulses();
        section_limits();
        invalid_data();
    } catch (std::string_view error) {
        std::cerr << error << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
