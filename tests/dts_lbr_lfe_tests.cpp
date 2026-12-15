// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/lbr_lfe.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa::dts::lbr;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

template<unsigned periods>
auto chunk16() {
    // Predictor +4096, index 52, 4-bit codes 4,3,3,4,3,3,12,11,...
    std::array<std::uint8_t, 3 + 8 * periods> chunk{0, 0x10, 52};
    constexpr std::uint8_t period[]{0x34, 0x43, 0x33, 0xbc, 0xcb, 0xbb, 0x34, 0xbc};
    for (unsigned i = 0; i < periods; ++i)
        std::copy_n(period, 8, chunk.begin() + 3 + i * 8);
    return chunk;
}

template<unsigned periods>
auto chunk24() {
    // tests/dts_express.py: predictor -1000000, index 95. Alternate
    // magnitudes 16 and 15, switching sign every eight codes.
    std::array<std::uint8_t, 4 + 12 * periods> chunk{0x40, 0x42, 0x8f, 95};
    constexpr std::uint8_t period[]{0xd0, 3, 0x3d, 0xd0, 3, 0x3d, 0xf0, 11, 0xbf, 0xf0, 11, 0xbf};
    for (unsigned i = 0; i < periods; ++i)
        std::copy_n(period, 12, chunk.begin() + 4 + i * 12);
    return chunk;
}

// Independent vectors: §9.6.5.2 deltas and scipy.signal.sosfilt on a
// continuous sequence of samples at indices 0,F,2F,... with F*32767/32768
// gain, using ellip(10, .01, 102, .32/F, output="sos").
void interpolation() {
    const auto narrow = chunk16<6>();
    const auto wide = chunk24<6>();
    constexpr struct {
        unsigned bits, frames, ratio;
        double first, middle, before, after, tail;
    } cases[]{
        {16, 1024, 16,  2.03011904401e-5, 0.156357376841, 0.168238012500, 0.164555695636, 0.167524655779},
        {16, 1024, 64,  8.00846240754e-5, 0.200181635195, 0.174862695775, 0.174569213476, 0.155263669497},
        {16, 1536, 16,  2.03011904401e-5, 0.164856912858, 0.173395940620, 0.167859591037, 0.173172479634},
        {16, 1536, 64,  8.00846240754e-5, 0.298806489690, 0.210816718387, 0.211225572678, 0.205851311430},
        {16, 2048, 32,  3.98603880818e-5, 0.156434338307, 0.166454693893, 0.164658474686, 0.165694246339},
        {16, 2048, 64,  8.00846240754e-5, 0.174569477333, 0.157063386404, 0.156488594651, 0.163438935810},
        {16, 3072, 32,  3.98603880818e-5, 0.164941078692, 0.170713733082, 0.167997833300, 0.170505740005},
        {16, 3072, 64,  8.00846240754e-5, 0.211263740262, 0.165719491349, 0.164996915132, 0.164193344701},
        {16, 6144, 64,  8.00846240754e-5, 0.164997886434, 0.169359654312, 0.168067734464, 0.169159161127},
        {24, 1024, 16, -1.10944757602e-5, 0.069722556291, 0.070247866128, 0.068043522865, 0.069932739250},
        {24, 1024, 64, -4.37657546828e-5,-0.036495172059, 0.065064588287, 0.064341102925, 0.070299767187},
        {24, 1536, 16, -1.10944757602e-5, 0.066351152641, 0.069719557254, 0.067557252534, 0.069903709457},
        {24, 1536, 64, -4.37657546828e-5, 0.097597121842,-0.052487426608,-0.051957280013,-0.059810224981},
        {24, 2048, 32, -2.17834570180e-5, 0.069762799444, 0.069204852200, 0.068082461382, 0.068912614289},
        {24, 2048, 64, -4.37657546828e-5, 0.064341102925, 0.070299767187, 0.069753546461, 0.068667992772},
        {24, 3072, 32, -2.17834570180e-5, 0.066392106260, 0.068698704058, 0.067597583656, 0.068882156761},
        {24, 3072, 64, -4.37657546828e-5,-0.051859252026, 0.066965617490, 0.066383030955, 0.068172767633},
        {24, 6144, 64, -4.37657546828e-5, 0.066383030955, 0.068172767633, 0.067588352622, 0.068355863658},
    };
    for (const auto& c : cases) {
        const auto source = c.bits == 16 ? Bytes{narrow} : Bytes{wide};
        const auto codes = [&](unsigned count) {
            return source.first(c.bits / 8 + 1 + count * (c.bits == 16 ? 4 : 6) / 8);
        };
        const auto input = codes(c.frames / c.ratio);
        std::array<float, 6144> output{};
        const auto pcm = std::span(output).first(c.frames);
        Lfe lfe;
        lfe.decode(input, c.bits, pcm);
        CHECK(std::abs(pcm.front() - c.first) < 1e-11);
        CHECK(std::abs(pcm[c.frames / 2] - c.middle) < 2e-8);
        CHECK(std::abs(pcm.back() - c.before) < 2e-8);
        const bool extended = !std::has_single_bit(c.frames);
        if (extended) {
            try {
                lfe.decode(codes(64), c.bits, pcm);
                throw std::runtime_error("Accepted a nominal chunk for an extended frame");
            } catch (std::string_view error) {
                CHECK(error.starts_with("invalid_"));
            }
        }
        if (c.frames < 4096) {
            const auto changed = c.ratio == 64 ? codes(extended ? 96 : 64) : codes(c.frames / 64);
            try {
                lfe.decode(changed, c.bits, pcm);
                throw std::runtime_error("Accepted a midstream interpolation ratio change");
            } catch (std::string_view error) {
                CHECK(error.starts_with("unsupported_"));
            }
        }
        lfe.decode(input, c.bits, pcm);
        CHECK(std::abs(pcm.front() - c.after) < 2e-8);
        CHECK(std::abs(pcm.back() - c.tail) < 2e-8);
    }
}

void long_frames() {
    const auto chunk = chunk24<4>();
    std::array<float, 8192> pcm{};
    Lfe lfe;
    lfe.decode(chunk, 24, std::span(pcm).first(4096));
    lfe.decode(chunk, 24, std::span(pcm).last(4096));
    constexpr struct { unsigned sample; double value; } expected[]{
        {0, -4.37657546828e-05}, {64, -0.000111215776077}, {512, -0.0364951720589},
        {745, 0.0830255455802}, {2048, 0.0697535464613}, {4095, 0.0686679927715},
        {4096, 0.0680728822559}, {4937, 0.115963207509}, {8191, 0.0683870086901},
    };
    for (const auto [i, value] : expected) CHECK(std::abs(pcm[i] - value) < 1e-8);
}

void predictor_limits() {
    // Table 9-36 limits Vp to ±1.3. Starting at the last step index,
    // 16 maximum positive codes followed by 16 maximum negative ones
    // give the same square wave in both formats.
    std::array<std::uint8_t, 19> narrow{0, 0, 100};
    std::fill_n(narrow.begin() + 3, 8, 0x77);
    std::fill_n(narrow.begin() + 11, 8, 0xff);
    std::array<std::uint8_t, 28> wide{0, 0, 0, 143};
    for (unsigned i = 4; i < 16; i += 3) {
        wide[i] = 0xdf;
        wide[i + 1] = 0xf7;
        wide[i + 2] = 0x7d;
    }
    std::fill_n(wide.begin() + 16, 12, 0xff);
    std::array<float, 2048> a{}, b{};
    Lfe{}.decode(narrow, 16, a);
    Lfe{}.decode(wide, 24, b);
    CHECK(a == b);
    CHECK(std::abs(a[512] - 1.25178242877) < 1e-7);
    CHECK(std::abs(a[2047] + 1.4869308994) < 1e-7);
}

void invalid_chunks() {
    for (const unsigned bits : {16u, 24u}) {
        std::array<std::uint8_t, 17> data{};
        auto chunk = std::span(data).first(bits == 16 ? 11 : 16);
        std::array<float, 1024> actual{}, reference{};
        Lfe lfe;
        lfe.decode(chunk, bits, actual);
        // Code 0 at the bottom step still advances Vp by half a quantizer interval.
        const double tail = bits == 16 ? 0.000285491573889 : 1.19482238592e-06;
        CHECK(std::abs(actual.back() - tail) < tail * 1e-6);
        auto clean = lfe;
        clean.decode(chunk, bits, reference);
        const auto reject = [&](Bytes invalid) {
            try {
                lfe.decode(invalid, bits, actual);
            } catch (std::string_view error) {
                CHECK(error.starts_with("invalid_"));
                return;
            }
            throw std::runtime_error("Accepted malformed LFE chunk");
        };
        reject(chunk.first(chunk.size() - 1));
        reject(data);
        chunk[bits / 8] = bits == 16 ? 101 : 144;
        reject(chunk);
        chunk[bits / 8] = 0;
        lfe.decode(chunk, bits, actual);
        CHECK(actual == reference);
    }
}
} // namespace

int main() {
    interpolation();
    long_frames();
    predictor_limits();
    invalid_chunks();
}
