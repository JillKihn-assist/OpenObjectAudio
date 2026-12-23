// SPDX-License-Identifier: Apache-2.0
#include "../src/backends/eac3_aht.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"
#ifdef OOA_HAVE_EAC3_AHT_VQ
#include <ooa_eac3_aht.hpp>
#endif

#include <cmath>
#include <numbers>
#include <string>

namespace {
using namespace ooa::eac3;

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + ": " #x); } while (false)

struct Payload {
    std::vector<std::uint8_t> data = std::vector<std::uint8_t>(32);
    int length{};

    void put(int width, int code) {
        eac3_fixture::write(data, length, width, static_cast<unsigned>(code));
        length += width;
    }

    Bits reader() const {
        ooa::BitReader bits(data);
        CHECK(bits.limit(length));
        return Bits(bits);
    }
};

struct Bin {
    std::uint8_t hebap, exponent;
    std::array<double, 6> x;
};

void check(const Payload& payload, std::initializer_list<Bin> bins, ParseStatus status = ParseStatus::ok) {
    AudioBlock block{};
    auto& c = block.channel[0]; // Coupling uses a nonzero absolute start bin.
    c.begin = c.end = 37;
    c.aht = true;
    for (const auto& bin : bins) {
        c.bap[c.end] = bin.hebap;
        c.exponents[c.end++] = bin.exponent;
    }

    auto scan = payload.reader();
    const auto allocation = std::span(c.bap).subspan(c.begin, bins.size());
    CHECK(aht_mantissas(scan, allocation) == (status != ParseStatus::invalid));
    if (status != ParseStatus::invalid) CHECK(scan.position() == static_cast<unsigned>(payload.length));

    AhtState state;
    std::array<float, 256> out{};
    auto bits = payload.reader();
    for (unsigned m = 0; m < 6; ++m) {
        block.index = m;
        out.fill(100.f);
        CHECK(decode_aht(bits, block, 0, state, out) == status);
        if (status != ParseStatus::ok) return;
        CHECK(bits.position() == scan.position());
        CHECK(out[c.begin - 1] == 100.f && out[c.end] == 100.f);
        // Direct six-point sum, independent of the factored implementation.
        unsigned k = c.begin;
        for (const auto& bin : bins) {
            double sum = bin.x[0];
            for (unsigned j = 1; j < 6; ++j)
                sum += std::numbers::sqrt2 * bin.x[j] * std::cos(std::numbers::pi * j * (2 * m + 1) / 12);
            const double expected = std::ldexp(sum, 1 - bin.exponent);
            CHECK(std::abs(out[k++] - expected) <= 1e-12 + 6e-8 * std::abs(expected));
        }
    }
}

void composite() {
    Payload p;
    p.put(2, 3);
    p.put(5, 5);  // Gains 1, 2, 4. Zero-bit and 16-bit bins have no gain.
    p.put(5, 18); // One final gain of 4.
    for (int x : {1, -1, 2, -2, 3, -3}) p.put(3, x);
    for (int x : {-1, 0, 1}) p.put(2, x);
    for (int x : {0, -1, -2}) {
        p.put(2, 2);
        p.put(2, x);
    }
    for (int x : {16384, 0, 0, 0, 0, 0}) p.put(16, x);
    p.put(1, 0);
    for (int x : {0, 1, 3, -1, -4}) {
        p.put(1, 1);
        p.put(3, x);
    }
    for (int x : {240, -240, 0, 0, 0, 0}) p.put(9, x);
    // Table E.2.6, HEBAP 8. Express the expected reconstruction points
    // directly in integer units of 2^-17, including both escape signs.
    constexpr double a = 37449. / 131072.;
    constexpr double b = 28087. / 131072.;
    check(p, {{8, 2, {a, -a, 2*a, -2*a, 3*a, -3*a}},
              {0, 1, {}},
              {8, 1, {-0.25, 0, 0.25, 0.5, -32767./65536, -27306./32768}},
              {19, 0, {0.5}},
              {8, 4, {0, 0.25, 0.25+b, 0.25+3*b, -1170./32768-b, -1170./32768-4*b}},
              {16, 12, {240./1024, -240./1024}}});
}

void binary_gains() {
    for (int mode : {1, 2}) {
        Payload p;
        p.put(2, mode);
        p.put(1, 1);
        const int width = mode == 1 ? 6 : 11;
        for (int x : {1, 2, 3, -1, -2, -3}) p.put(width - mode, x);
        for (int x : {1, 0, 0, 0, 0, 0}) p.put(width + 1, x);
        const double step = 2. / (1 << width);
        const double first = (1. + (mode == 1 ? 258. : 8.) / 32768) / (1 << width);
        const std::uint8_t active = mode == 1 ? 11 : 16;
        check(p, {{active, 0, {step, 2*step, 3*step, -step, -2*step, -3*step}},
                  {static_cast<std::uint8_t>(active + 1), 1, {first}}});
    }
}

void vectors() {
#ifdef OOA_HAVE_EAC3_AHT_VQ
    unsigned row = 0;
    std::uint8_t hebap = 0;
    for (int width : {2, 3, 4, 5, 7, 8, 9}) {
        ++hebap;
        for (int index = 0; index < (1 << width); ++index) {
            Payload p;
            p.put(2, 0);
            p.put(width, index);
            Bin vector{hebap, 2, {}};
            for (unsigned j = 0; j < 6; ++j) vector.x[j] = aht_vq::vectors[row][j] / 32768.;
            check(p, {vector});
            ++row;
        }
    }
#else
    Payload p;
    p.put(2, 0);
    p.put(2, 1);
    check(p, {{1, 2, {}}}, ParseStatus::unsupported);
#endif
}

void malformed() {
    Payload reserved;
    reserved.put(2, 3);
    reserved.put(5, 27);
    check(reserved, {{8, 0, {}}}, ParseStatus::invalid);

    Payload truncated;
    truncated.put(2, 2);
    truncated.put(1, 1);
    truncated.put(5, 0); // Five zero small words, followed by a truncated large code.
    truncated.put(1, 1);
    truncated.put(2, 0);
    check(truncated, {{8, 0, {}}}, ParseStatus::invalid);
}
} // namespace

int main() {
    composite();
    binary_gains();
    vectors();
    malformed();
}
