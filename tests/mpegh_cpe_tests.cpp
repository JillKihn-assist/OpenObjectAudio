// SPDX-License-Identifier: Apache-2.0
#include "../src/mpegh/cpe.hpp"

#include <array>
#include <cmath>
#include <initializer_list>
#include <numbers>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using ooa::BitReader;
using ooa::mpegh::Cpe;
using Pcm = std::array<float, 2048>;
using Wave = std::array<double, 2048>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

BitReader payload(std::span<const std::uint8_t> au) {
    BitReader bits(au);
    CHECK(bits.skip(1)); // independency flag
    return bits;
}

struct Bin {
    unsigned k;
    int value;
    int scale;
};

// Direct cosine sum over the expected decoded L/R spectra.
Wave wave(std::initializer_list<Bin> bins) {
    Wave result{};
    for (const auto& [k, value, scale] : bins) {
        const auto amplitude = std::copysign(std::pow(std::abs(value), 4. / 3), value)
                             * std::exp2((scale - 100) / 4.) / (32768 * 1024);
        for (unsigned t = 0; t < result.size(); ++t) {
            const double basis = std::cos(std::numbers::pi / 1024 * (t + 512.5) * (k + .5));
            result[t] += amplitude * basis * std::sin(std::numbers::pi / 2048 * (t + .5));
        }
    }
    return result;
}

void compare(const Pcm& pcm, unsigned ch, const Wave& block, const Wave& previous = {}) {
    for (unsigned t = 0; t < 1024; ++t)
        CHECK(std::abs(pcm[2 * t + ch] - (block[t] + previous[1024 + t])) <= 1e-7);
}

void stereo_and_overlap() {
    // Synthetic VARIABLE spectra from verify_mpegh_main.py. The 3/18-band
    // pair has ms_used = 101100101000001011. The 49/2 pair uses all M/S.
    constexpr std::uint8_t mixed[]{
        0x88, 0x0c, 0x93, 0x65, 0x05, 0xa7, 0x05, 0xf6, 0x17, 0xcb, 0x45, 0xa2,
        0x37, 0x24, 0x22, 0xca, 0x30, 0x00, 0x00, 0xfc, 0x69, 0x1e, 0x3d, 0x6f,
        0xcd, 0xcf, 0xb0,
    };
    constexpr std::uint8_t all[]{
        0x88, 0xc4, 0x14, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1b, 0x4e,
        0xb7, 0x00, 0x84, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x2f, 0xa2, 0x02, 0x9a,
        0x55, 0x8b, 0xb8, 0xfd, 0x80,
    };
    const auto left = wave({{0, 4, 156}, {1, -3, 156}, {6, 2, 154}, {7, 5, 154}, {11, -10, 159}, {26, 4, 163}});
    const auto right = wave({{0, 4, 156}, {1, -3, 156}, {11, -10, 159}, {22, -7, 163}, {23, 1, 163}, {26, -4, 163}});
    Cpe initial;
    Pcm pcm;
    CHECK(initial.decode(payload(mixed), pcm).empty());
    compare(pcm, 0, left);
    compare(pcm, 1, right);
    Cpe decoder(std::move(initial));
    const auto saved = pcm;
    auto damaged = std::to_array(all);
    damaged.back() |= 1; // Nonzero alignment after the final FAC flag.
    CHECK(!decoder.decode(payload(damaged), pcm).empty());
    CHECK(pcm == saved);
    CHECK(decoder.decode(payload(all), pcm).empty());
    // Both spectra contribute to bin 7 at different scales.
    compare(pcm, 0, wave({{6, -9, 144}, {7, 24, 144}, {801, -5, 144}, {5, 3, 169}, {7, -1, 169}}), left);
    compare(pcm, 1, wave({{6, -9, 144}, {7, 24, 144}, {801, -5, 144}, {5, -3, 169}, {7, 1, 169}}), right);

    // Global gain starts at bit 42. Its next two deltas are -2 and +5.
    for (unsigned gain : {0u, 255u}) {
        auto overflow = std::to_array(mixed);
        overflow[5] = static_cast<std::uint8_t>((mixed[5] & 0xc0) | (gain >> 2));
        overflow[6] = static_cast<std::uint8_t>((mixed[6] & 0x3f) | (gain << 6));
        CHECK(!decoder.decode(payload(overflow), pcm).empty());
    }
    decoder.reset();
    constexpr std::uint8_t no_bands[]{0x88, 0x02, 0, 0, 0, 0};
    CHECK(decoder.decode(payload(no_bands), pcm).empty());
    CHECK(pcm == Pcm{});
}

void arithmetic_bounds() {
    // Eleven escapes, (8191, -8190), ARITH_STOP, empty right channel.
    constexpr std::uint8_t limit[]{
        0x88, 0x04, 0x00, 0x6c, 0, 0, 0, 0, 0x15, 0x10, 0, 0, 0xb5, 0xdd, 0x80, 0,
    };
    // Same framing with twelve escapes for (8192, -8192).
    constexpr std::uint8_t beyond[]{
        0x88, 0x04, 0x00, 0x6c, 0, 0, 0, 0, 0x07, 0xe6, 0xdf, 0xf7, 0xe7, 0x80, 0,
    };
    Cpe decoder;
    Pcm pcm;
    CHECK(!decoder.decode(payload(beyond), pcm).empty());
    CHECK(decoder.decode(payload(limit), pcm).empty());
    const auto high = wave({{0, 8191, 108}, {1, -8190, 108}});
    compare(pcm, 0, high);
    compare(pcm, 1, {});

    // SHORT is a 56-bit AU starting at bit 3, with only three bits for
    // the second arithmetic payload. The following five bits belong
    // to the enclosing element and must stay outside the preview.
    constexpr std::uint8_t nested[]{0xb1, 0x00, 0xc5, 0xe0, 0x75, 0x34, 0x0c, 0x1f};
    const auto frame = BitReader::from_range({nested, 4, 55}).value();
    // Cut inside the arithmetic payload, then just before the FAC flag.
    for (unsigned length : {50u, 51u}) {
        auto partial = frame;
        CHECK(partial.limit(length));
        CHECK(!decoder.decode(partial, pcm).empty());
    }
    CHECK(decoder.decode(frame, pcm).empty());
    compare(pcm, 0, wave({{0, 1, 188}}), high);
    compare(pcm, 1, {});
}
} // namespace

int main() {
    stereo_and_overlap();
    arithmetic_bounds();
}
