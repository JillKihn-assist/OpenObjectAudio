// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/asf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace ooa::ac4;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

AsfSpectrum decode(Bytes data, unsigned index = 13, unsigned rate = 48000) {
    return decode_mono_asf({.sample_rate = rate, .frame_rate_index = index},
                           {.sample_rate = rate, .channel_mode = 0}, data);
}

void reject(const AsfSpectrum& result) {
    CHECK(!result.error.empty() && result.lines.empty() && !result.consumed_bits);
}

void mono() {
    // Self-authored Part 1 mono audio_data. Section 0 skips bands 0–15.
    // In band 16 (lines 84–91), book 1 symbols 49 and 31 give (0,±1,0,0).
    // The second quad is silent. Reference scale 132 gives a gain of 256.
    for (const int sign : {-1, 1}) {
        const auto word = static_cast<std::uint8_t>(sign < 0 ? 9 : 14);
        const std::uint8_t data[]{0x28, 0x83, 0xc4, word, 0xc2, 0x00, 0xff};
        const auto s = decode(data);
        CHECK(s.error.empty() && s.consumed_bits == 42 && s.max_sfb == 17);
        CHECK(s.lines.size() == 2048 && s.lines[85] == 256 * sign);
        CHECK(std::count(s.lines.begin(), s.lines.end(), 0.) == 2047);
    }
    constexpr std::uint8_t silence[]{0x20, 0x00, 0x00};
    const auto s = decode(silence, 3);
    CHECK(s.error.empty() && s.consumed_bits == 18 && s.max_sfb == 0);
    CHECK(s.lines.size() == 1536 && std::count(s.lines.begin(), s.lines.end(), 0.) == 1536);
}

void codebooks() {
    // Eleven four-line bands, one section per book in ascending order.
    // The last pair of escapes uses both the 4-bit and 12-bit suffix.
    // The scale differences include the two 17-bit words for ±60.
    constexpr std::uint8_t data[]{
        0x25, 0x88, 0x08, 0x06, 0x04, 0x02, 0x81, 0x80, 0xe0, 0x80, 0x48, 0x28,
        0x16, 0x00, 0xb8, 0xa0, 0x03, 0x51, 0xe4, 0x00, 0xe1, 0x00, 0x0f, 0xc1,
        0x28, 0x26, 0x14, 0x05, 0x40, 0x34, 0xa0, 0x20, 0xa4, 0xac, 0x0f, 0xf7,
        0xff, 0x9e, 0xd9, 0x85, 0x34, 0x62, 0x00, 0x00, 0x40, 0x00, 0x0b, 0x80};
    constexpr int q[]{
        1, 0, 1, -1,    1, -1, 0, -1,    0, -2, 1, -2,    2, -1, 0, 1,
        -4, 2, 0, -3,   3, -4, 1, 0,    -5, 0, 7, 1,     0, 3, -6, 0,
        11, -8, 0, 1,  -12, 6, 1, 0,   -16, 8191, 0, -4};
    constexpr int scale[]{102, 106, 104, 105, 104, 100, 160, 100, 102, 102, 102};
    const auto s = decode(data, 2);
    CHECK(s.error.empty() && s.consumed_bits == 378 && s.max_sfb == 11 && s.lines.size() == 2048);
    for (unsigned i = 0; i < std::size(q); ++i) {
        const double expected = std::copysign(std::pow(std::abs(q[i]), 4. / 3.), q[i])
                              * std::pow(2., (scale[i / 4] - 100) / 4.);
        CHECK(std::abs(expected - s.lines[i]) <= std::abs(expected) * 1e-13);
    }
    CHECK(std::count(s.lines.begin() + std::size(q), s.lines.end(), 0.) == 2048 - std::size(q));
    for (unsigned n = 0; n < std::size(data); ++n) reject(decode(Bytes(data).first(n)));
}

void band_limits() {
    // A length escape skips every band except the last. Its last quad
    // carries (0,0,0,-1), scaled by 1/2. Test both 2048-line sample rates.
    constexpr std::uint8_t a[]{0x3b, 0x87, 0xec, 0x20, 0xff, 0xfe, 0xb6, 0x00};
    constexpr std::uint8_t b[]{0x3e, 0x87, 0xf8, 0x20, 0xff, 0xfe, 0xb6, 0x00};
    constexpr std::uint8_t c[]{0x3f, 0x87, 0xfc, 0x20, 0xff, 0xfe, 0xb6, 0x00};
    struct Case { Bytes bytes; unsigned index, rate, length, bands; };
    const Case cases[]{
        {a, 3, 48000, 1536, 55}, {a, 4, 48000, 1536, 55}, {b, 0, 48000, 1920, 61},
        {b, 1, 48000, 1920, 61}, {c, 2, 48000, 2048, 63}, {c, 13, 44100, 2048, 63}};
    for (auto [bytes, index, rate, length, bands] : cases) {
        const auto s = decode(bytes, index, rate);
        CHECK(s.error.empty() && s.consumed_bits == 61 && s.max_sfb == bands);
        CHECK(s.lines.size() == length && s.lines.back() == -0.5);
        CHECK(std::count(s.lines.begin(), s.lines.end(), 0.) == length - 1);
    }
    reject(decode(c, 1));
    reject(decode(b, 3));

    // Books 1,0,1,1,0,1. Bands 0 and 3 are coded silent. Only band 5
    // consumes a scale difference (+4) relative to the first active band.
    constexpr std::uint8_t gaps[]{0x23, 0x08, 0x00, 0x02, 0x10, 0x00, 0x82, 0xea, 0x59, 0x05, 0x00};
    const auto s = decode(gaps);
    CHECK(s.error.empty() && s.consumed_bits == 81 && s.max_sfb == 6);
    CHECK(s.lines[9] == 1 && s.lines[21] == -2);
    CHECK(std::count(s.lines.begin(), s.lines.end(), 0.) == 2046);
}

void invalid_data() {
    constexpr std::uint8_t magnitude[]{0x20, 0xd8, 0x2b, 0x7f, 0xc0, 0x00, 0x07, 0x64, 0x00}; // 8192
    constexpr std::uint8_t low[]{0x21, 0x08, 0x5c, 0x90, 0x06}; // 0 - 1
    constexpr std::uint8_t high[]{0x21, 0x08, 0x5c, 0x9f, 0xf4, 0x00}; // 255 + 1
    reject(decode(magnitude));
    reject(decode(low));
    reject(decode(high));
    constexpr std::uint8_t invalid[][5]{
        {0x20, 0xe0},       // Reserved codebook 12.
        {0x20, 0x80, 0x40}, // Two bands in a one-band spectrum.
        {0x20, 0x8f, 0xc0}, // Escaped section length exceeds max_sfb.
        {0x80}, {0x40}, {0x00}, {0x20, 0, 0x40}, // A-SPX, SSF, partial blocks, noise fill.
    };
    for (const auto& data : invalid) reject(decode(data));
    constexpr std::uint8_t mono[]{0x20, 0, 0};
    reject(decode(mono, 7));
    const Ac4Frame frame{.sample_rate = 48000, .frame_rate_index = 13};
    reject(decode_mono_asf(frame, {.sample_rate = 48000, .channel_mode = 1}, mono));
    reject(decode_mono_asf(frame, {.sample_rate = 96000, .channel_mode = 0}, mono));
    reject(decode_mono_asf(frame, {.hsf_substream = 1, .sample_rate = 48000, .channel_mode = 0}, mono));
}
} // namespace

int main() try {
    mono();
    codebooks();
    band_limits();
    invalid_data();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
