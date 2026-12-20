// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/asf.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <initializer_list>
#include <iostream>
#include <limits>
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

AsfSpectrum decode(Bytes data, unsigned index = 13, unsigned rate = 48000, unsigned mode = 0,
                   unsigned sequence = 0) {
    return decode_asf({.sequence_counter = sequence, .sample_rate = rate, .frame_rate_index = index},
                      {.sample_rate = rate, .channel_mode = mode}, data);
}

std::vector<std::uint8_t> pack(std::string_view binary) {
    std::vector<std::uint8_t> bytes((binary.size() + 7) / 8);
    for (std::size_t i = 0; i < binary.size(); ++i)
        if (binary[i] == '1') bytes[i / 8] |= 0x80 >> (i % 8);
    return bytes;
}

void reject(const AsfSpectrum& result) {
    CHECK(!result.error.empty() && !result.consumed_bits);
    for (const auto& lines : result.lines) CHECK(lines.empty());
    for (const auto& lengths : result.block_lengths) CHECK(lengths.empty());
}

void mono() {
    // Self-authored Part 1 mono audio_data. Section 0 skips bands 0–15.
    // In band 16 (lines 84–91), book 1 symbols 49 and 31 give (0,±1,0,0).
    // The second quad is silent. Reference scale 132 gives a gain of 256.
    for (const int sign : {-1, 1}) {
        const auto word = static_cast<std::uint8_t>(sign < 0 ? 9 : 14);
        const std::uint8_t data[]{0x28, 0x83, 0xc4, word, 0xc2, 0x00, 0xff};
        const auto s = decode(data);
        CHECK(s.error.empty() && s.consumed_bits == 42 && s.max_sfb[0] == 17);
        CHECK(s.block_lengths[0] == std::vector<unsigned>{2048});
        CHECK(s.lines[1].empty() && s.block_lengths[1].empty());
        CHECK(s.lines[0].size() == 2048 && s.lines[0][85] == 256 * sign);
        CHECK(std::count(s.lines[0].begin(), s.lines[0].end(), 0.) == 2047);
    }
    constexpr std::uint8_t silence[]{0x20, 0x00, 0x00};
    const auto s = decode(silence, 3);
    CHECK(s.error.empty() && s.consumed_bits == 18 && s.max_sfb[0] == 0);
    CHECK(s.lines[0].size() == 1536 && std::count(s.lines[0].begin(), s.lines[0].end(), 0.) == 1536);
}

void stereo() {
    // Two independent long-window headers, two bands on the left and one
    // on the right. Book 1 (0,±1,0,0) at reference scales 108 and 104.
    const std::string headers = "000" "01000010" "01000001";
    const std::string left = "000100001" "01110" "01001" "01101100" "1" "0";
    const std::string right = "000100000" "01001" "01101000" "0";
    const auto pair = [](Bytes data) { return decode(data, 13, 48000, 1); };
    const auto independent = pair(pack(headers + left + right));
    CHECK(independent.error.empty() && independent.consumed_bits == 71);
    CHECK(independent.max_sfb[0] == 2 && independent.max_sfb[1] == 1);
    const auto& l = independent.lines[0];
    const auto& r = independent.lines[1];
    CHECK(l.size() == 2048 && l[1] == 4 && l[5] == -4 && std::count(l.begin(), l.end(), 0.) == 2046);
    CHECK(r.size() == 2048 && r[1] == -2 && std::count(r.begin(), r.end(), 0.) == 2047);

    // Common header. Each band has (I0,I1)=(4,-2) on its second line.
    const std::string common = "001" "1000101";
    const std::string tracks =
        "000100100" "0111001110011100111001110" "01101100" "1111" "0"
        "000100100" "0100101001010010100101001" "01101000" "1111" "0";
    struct Case {
        const char* params;
        std::array<double, 5> left, right;
    };
    const Case cases[]{
        {"00", {4, 4, 4, 4, 4}, {-2, -2, -2, -2, -2}},
        {"01" "10100", {2, 4, 2, 4, 4}, {6, -2, 6, -2, -2}},
        {"10", {2, 2, 2, 2, 2}, {6, 6, 6, 6, 6}},
        // Full SAP. Pair deltas +2, -3, +1 give alpha = 2, -1, 0.
        {"111" "0101" "0010" "0100", {2.8, 2.8, 1.6, 1.6, 2}, {5.2, 5.2, 6.4, 6.4, 6}},
        // Mask 101. The skipped pair resets the last predictor to zero.
        {"110" "101" "0101" "0010", {2.8, 2.8, 4, 4, 0.8}, {5.2, 5.2, -2, -2, 7.2}},
    };
    for (const auto& c : cases) {
        const auto binary = common + c.params + tracks;
        const auto data = pack(binary);
        const auto s = pair(data);
        CHECK(s.error.empty() && s.consumed_bits == binary.size());
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto& lines = s.lines[ch];
            CHECK(s.max_sfb[ch] == 5 && lines.size() == 2048);
            CHECK(std::count(lines.begin(), lines.end(), 0.) == 2043);
            const auto& expected = ch == 0 ? c.left : c.right;
            for (unsigned b = 0; b < 5; ++b) CHECK(std::abs(lines[b * 4 + 1] - expected[b]) < 1e-13);
        }
        for (std::size_t n = 0; n < data.size(); ++n) reject(pair(Bytes(data).first(n)));
    }

    // A-SPX or right SSF.
    for (const auto bit : {0u, 1u, 11u}) {
        auto bad = headers + left + right;
        bad[bit] = bad[bit] == '0' ? '1' : '0';
        reject(pair(pack(bad)));
    }
    reject(pair(pack(headers + left + "1100" + right.substr(4)))); // Reserved right codebook.
}

// One active line at bin 1 in a single band. Book 1 encodes (0,+1,0,0).
std::string impulse(unsigned exponent, bool short_section = false) {
    return std::string(short_section ? "0001000" : "000100000") + "01110"
         + std::bitset<8>(100 + 4 * exponent).to_string() + "0";
}

void check_impulses(const std::string& bits, unsigned mode, std::initializer_list<double> levels) {
    const auto bytes = pack(bits);
    const auto s = decode(bytes, 13, 48000, mode);
    CHECK(s.error.empty() && s.consumed_bits == bits.size());
    unsigned ch = 0;
    for (const auto level : levels) {
        const auto& lines = s.lines[ch];
        CHECK(s.max_sfb[ch] == 1 && s.block_lengths[ch] == std::vector<unsigned>{2048});
        CHECK(lines.size() == 2048 && std::abs(lines[1] - level) < 1e-13);
        CHECK(std::count(lines.begin(), lines.end(), 0.) == 2047);
        ++ch;
    }
    for (; ch < s.lines.size(); ++ch) CHECK(s.lines[ch].empty() && s.block_lengths[ch].empty());
    reject(decode(Bytes(bytes).first(bytes.size() - 1), 13, 48000, mode));
}

void multichannel_matrices() {
    // Table 178 evaluated by row against [1,2,4] with SAP gains +0.2,-0.3.
    constexpr double front[][3]{
        {6.24, -1.2, 0.16}, {0.6, 6.38, 0.42}, {5.64, 4.76, -3.2},
        {-1.7, 6.4, 3.7}, {5.2, -1.8, 5.8}, {1.9, 0.1, 6.8},
        {4.6, 3.4, 3.4}, {3.2, 6.4, 1.6}, {0.4, 3.6, 5.8},
        {7.84, 1.2, 5.76}, {2.2, 5.54, 6.06}, {7.32, 5.48, -2.4},
    };
    const auto three = impulse(0) + impulse(1) + impulse(2);
    const auto rear = impulse(3) + impulse(4);
    for (unsigned i = 0; i < std::size(front); ++i) {
        const auto [l, r, c] = front[i];
        const auto header = "1000001" + std::bitset<4>(i).to_string() + "1110101" "1110010";
        check_impulses("01" + header + three, 2, {l, r, c});
        // 5.0 configuration 1. A separate M/S pair supplies Ls,Rs.
        check_impulses("00001" + header + three + "1100000110" + rear, 3, {l, r, c, 24, -8});

        // Table 179 with [1,2,4,8,16]. The remaining three parameters
        // are M/S, SAP -0.3 and SAP +0.1. LFE carries its own +32.
        const auto five = header + "10" "1110010" "1110100" + three + rear;
        check_impulses("000001" + impulse(5) + "11" + five, 4,
                       {0.7 * l + 24, 1.1 * r - 8, c, 1.3 * l - 24, 0.9 * r + 8, 32});
    }

    // §5.3.3.4. Four-channel matrix with gains +0.2, 0, -0.3, +0.1.
    // Input [1,2,4,8] followed by a separate centre track.
    const auto four = "1000001" "1110101" "10" "1110010" "1110100" + three + impulse(3);
    check_impulses("00010" + four + "01000001" + impulse(4), 3, {14.24, -5.32, 16, -7.84, 2.92});

    // Supply complete, otherwise decodable data for undefined selectors.
    for (unsigned i = 12; i < 16; ++i) {
        const auto header = "1000001" + std::bitset<4>(i).to_string();
        reject(decode(pack("01" + header + "0000" + three), 13, 48000, 2));
        reject(decode(pack("00011" + header + "0000000000" + three + rear), 13, 48000, 3));
    }
}

void multichannel_pairs() {
    // 3.0 configuration 0 uses stereo_data and mono_data(0), each
    // independent track carrying an explicit frontend selector.
    const auto lr = "0" "01000001" "01000001" + impulse(0) + impulse(1);
    check_impulses("00" + lr + "01000001" + impulse(2), 2, {1, 2, 4});
    reject(decode(pack("00" + lr + "11000001" + impulse(2)), 13, 48000, 2)); // Centre SSF.

    // Table 180. Independent two_channel_data skips the frontend bits.
    // The next element uses masked M/S and the final one is the centre.
    const auto pairs = "0" "1000001" "1000001" + impulse(0) + impulse(1)
                     + "1" "1000001" "011" + impulse(2) + impulse(3) + "01000001" + impulse(4);
    check_impulses("000000" + pairs, 3, {1, 2, 16, 12, -4});
    check_impulses("000001" + pairs, 3, {1, 12, 16, 2, -4});
    for (unsigned codec = 1; codec < 8; ++codec)
        reject(decode(pack(std::bitset<3>(codec).to_string() + "000" + pairs), 13, 48000, 3));

    // A 512-line frame has a two-bit LFE header. Group Ls as two
    // 256-line windows while all other channels use one transform.
    const auto bits = "000" "01" + impulse(5, true) + "001"
                    + "0" "10000001" "01000011" + impulse(0, true)
                    + "0001000" "1" "01110" "01101000" "0"
                    + "1" "10000001" "00" + impulse(2, true) + impulse(3, true)
                    + "010000001" + impulse(4, true);
    const auto bytes = pack(bits);
    const auto s = decode(bytes, 10, 48000, 4);
    CHECK(s.error.empty() && s.consumed_bits == bits.size());
    constexpr double levels[]{1, 4, 16, 2, 8, 32};
    for (unsigned ch = 0; ch < std::size(levels); ++ch) {
        CHECK(s.block_lengths[ch] == std::vector<unsigned>(ch == 3 ? 2 : 1, ch == 3 ? 256 : 512));
        CHECK(s.lines[ch].size() == 512 && s.lines[ch][ch == 3 ? 257 : 1] == levels[ch]);
        CHECK(std::count(s.lines[ch].begin(), s.lines[ch].end(), 0.) == 511);
    }
    for (std::size_t n = 0; n < bytes.size(); ++n) reject(decode(Bytes(bytes).first(n), 10, 48000, 4));
}

std::string grouped_impulse(unsigned exponent) {
    return "000100000" "000100000" "01110" "01110" + std::bitset<8>(100 + 4 * exponent).to_string() + "10";
}

void multichannel_groups() {
    // Two 1024-line groups. Independent time predictors give gains
    // (+0.2,+0.3) and (-0.3,-0.1). Couple the rear tracks by M/S,
    // then leave L,Ls unchanged and apply M/S to R,Rs in group 0 only.
    std::string bits = "00011" "011110000010" "0000" "111101010100" "111100100101" "10" "00" "0110";
    for (unsigned i = 0; i < 5; ++i) bits += grouped_impulse(i);
    const auto s = decode(pack(bits), 13, 48000, 3);
    CHECK(s.error.empty() && s.consumed_bits == bits.size());
    constexpr double expected[][5]{{6.24, -9.2, 0.16, 24, 6.8}, {6.97, -1.3, -0.37, 24, -8}};
    for (unsigned ch = 0; ch < 5; ++ch) {
        CHECK(s.block_lengths[ch] == std::vector<unsigned>(2, 1024));
        for (unsigned g = 0; g < 2; ++g)
            CHECK(std::abs(s.lines[ch][1024 * g + 1] - expected[g][ch]) < 1e-13);
    }
}

void additional_sap() {
    // Table 33, coding_config 3. Two 1024-line groups with preliminary
    // A..E = 1,2,4,8,16. M/S of 32 and 64 gives F=96 and G=-32.
    // Per-side time prediction: +0.2 to +0.3 and -0.3 to -0.1.
    std::string bits = "00" "11" "011110000010" "0000" "0000000000";
    for (unsigned i = 0; i < 5; ++i) bits += grouped_impulse(i);
    bits += "1" "111101010100" "111100100101" "1" "011110000010" "10";
    bits += grouped_impulse(5) + grouped_impulse(6);
    const auto data = pack(bits);
    for (unsigned mode : {5, 7, 9}) {
        const auto s = decode(data, 13, 48000, mode);
        CHECK(s.error.empty() && s.consumed_bits == bits.size());
        constexpr double back[][7]{{1, 2, 4, 105.6, -20.8, -89.6, 52.8}, {1, 2, 4, 106.4, -17.6, -90.4, 49.6}};
        constexpr double front[][7]{{97.2, -30.6, 4, 8, 16, -95.2, 34.6}, {97.3, -30.2, 4, 8, 16, -95.3, 34.2}};
        for (unsigned ch = 0; ch < 7; ++ch) {
            CHECK(s.block_lengths[ch] == std::vector<unsigned>(2, 1024));
            for (unsigned g = 0; g < 2; ++g) {
                const auto expected = mode == 5 ? back[g][ch] : front[g][ch];
                CHECK(std::abs(s.lines[ch][1024 * g + 1] - expected) < 1e-13);
            }
        }
        for (std::size_t n = 0; n < data.size(); ++n) reject(decode(Bytes(data).first(n), 13, 48000, mode));
    }
    // Table 98: all other modes require A-SPX.
    for (unsigned codec = 1; codec < 4; ++codec) {
        auto other = data;
        other.front() |= codec << 6;
        reject(decode(other, 13, 48000, 5));
    }
}

void noise_fill() {
    // First draws from Table C.10 at sequence 0. The two indices traverse
    // adjacent triangular numbers (0,1), (1,3), (3,6), ... before wrap.
    constexpr float draws[]{
        1.61312103f, 0.326880991f, -0.310893983f, 1.31978106f,
        1.12594199f, -0.547692060f, -1.44154811f, -0.645716012f,
        -0.522976995f, -0.586849034f, 0.294001997f, -0.570960045f,
        0.186626017f, 2.13662601f, 0.177919984f, -1.92299998f,
        -0.425566971f, 0.340749025f, -0.400041997f, -0.916306019f};

    // Bands 1 and 5 carry +2 and -4. Band 2 is a coded zero quad.
    // SNF deltas +2, +2, escape, -2, 0 yield gains 2, 2, 0, 1, ~2.
    const std::string bits =
        "001000111" "000000000" "000100001" "000000001" "000100000" "000000000"
        "01110" "1" "01001" "01101000" "000101" "1" "000110" "000110" "0011" "110" "0110";
    const auto bytes = pack(bits);
    const auto s = decode(bytes);
    CHECK(s.error.empty() && s.consumed_bits == bits.size());
    const auto& x = s.lines[0];
    CHECK(x[5] == 2 && x[21] == -4 && std::count(x.begin(), x.end(), 0.) == 2048 - 18);
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(x[i] == 2 * draws[i]);
        CHECK(x[8 + i] == 2 * draws[4 + i]);
        CHECK(x[12 + i] == 0 && x[16 + i] == draws[8 + i]);
        CHECK(std::abs(x[24 + i] - 2 * draws[12 + i]) < 1e-8);
    }
    for (std::size_t n = 0; n < bytes.size(); ++n) reject(decode(Bytes(bytes).first(n)));

    // One +2 in the second of two 480 windows gives mean square 1/2.
    // Deltas +1, 0, +2 cross the switch to a single 960 window.
    const std::string mixed =
        "000" "10" "11" "000011" "000001" "1" "0001010" "000000000"
        "1" "01110" "1111" "01101000" "1" "0111" "0110" "000110";
    const auto m = decode(pack(mixed), 0);
    CHECK(m.error.empty() && m.consumed_bits == mixed.size() && m.lines[0][481] == 2);
    constexpr unsigned starts[]{4, 484, 8, 488, 960};
    for (unsigned i = 0; i < std::size(draws); ++i)
        CHECK(std::abs(m.lines[0][starts[i / 4] + i % 4] - (i < 16 ? 1 : 2) * draws[i]) < 1e-8);

    // Each track starts its own sequence. Noise gains 1 and 2 precede
    // SAP with alpha=2, so L = 3.2 * noise and R = -1.2 * noise.
    const std::string track = "000100001" "01110" "1" "01101000" "1";
    const auto stereo = "001" "1000010" "111" "0101" + track + "0110" + track + "000110";
    const auto pair = decode(pack(stereo), 13, 48000, 1);
    CHECK(pair.error.empty() && pair.consumed_bits == stereo.size());
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(std::abs(pair.lines[0][4 + i] - 3.2 * draws[i]) < 1e-13);
        CHECK(std::abs(pair.lines[1][4 + i] + 1.2 * draws[i]) < 1e-13);
    }
    const auto truncated = pack(stereo);
    reject(decode(Bytes(truncated).first(truncated.size() - 1), 13, 48000, 1));

    // Independent tracks. L signals SNF with no gaps. R gets the
    // reference for its silent first window from the second group.
    const std::string separate =
        "000" "01000001" "00" "11" "11" "000001" "0"
        "000100000" "01110" "01101000" "1"
        "000000000" "000100000" "01001" "01101000" "1" "0110";
    const auto lr = decode(pack(separate), 13, 48000, 1);
    CHECK(lr.error.empty() && lr.consumed_bits == separate.size());
    CHECK(lr.lines[0][1] == 2 && lr.lines[1][1025] == -2);
    for (unsigned i = 0; i < 4; ++i) CHECK(lr.lines[1][i] == draws[i]);

    // No coded reference. Pseudocode 22 leaves the initial level at -1000.
    const auto silent = decode(pack("001000001" "000000000" "01100100" "1" "000111"));
    CHECK(silent.error.empty() && silent.consumed_bits == 33);
    CHECK(silent.lines[0][0] == std::ldexp(double(draws[0]), -498));
    const auto empty = decode(pack("001000000" "01100100" "1"));
    CHECK(empty.error.empty() && empty.consumed_bits == 18);
}

void noise_sequence_and_range() {
    // Sixteen 128 windows, fourteen bands each. A single +2 in the first
    // band gives unit RMS. All remaining 223 bands carry SNF deltas.
    std::string prefix = "0000000" "1110" "000000000000000" "0001000" "0000111101";
    for (unsigned i = 1; i < 16; ++i) prefix += "0000111110";
    prefix += "01110" "01101000" "1";
    const auto run = [&](unsigned sequence, std::string_view delta = "0110", unsigned dip = 0) {
        auto bits = prefix;
        for (unsigned b = 0; b < 223; ++b) bits += b < dip ? "0000001" : delta;
        auto s = decode(pack(bits), 13, 48000, 0, sequence);
        CHECK(s.error.empty() && s.consumed_bits == bits.size());
        return s;
    };
    const auto a = run(0), b = run(1);
    CHECK(b.lines[0][4] == -0.0493859984f);
    CHECK(std::equal(a.lines[0].begin() + 4 + 255, a.lines[0].end(), b.lines[0].begin() + 4));
    CHECK(run(256).lines == a.lines);
    CHECK(run(1020).lines[0][4] == 2.10838318f);

    // +4 throughout. In the second run 135 initial -16 deltas underflow
    // the gain before it recovers. Both runs must reach the same draws.
    const auto peak = run(0, "000111"), dip = run(0, "000111", 135);
    CHECK(std::abs(peak.lines[0].back()) > std::numeric_limits<float>::max());
    for (unsigned i = 2032; i < 2048; ++i) {
        CHECK(peak.lines[0][i] == std::ldexp(a.lines[0][i], 446));
        CHECK(dip.lines[0][i] == std::ldexp(a.lines[0][i], -904));
    }
}

void high_frame_rates() {
    // Tables B.5–B.6. Skip all but the highest band, using the escaped
    // section length and the one-band section for the chosen transform.
    struct Case {
        unsigned index, length, bands, start;
        const char* sections;
    };
    constexpr auto a = "0000" "11111" "10000" "0001" "00000"; // 48 + 1
    constexpr auto b = "0000" "11111" "01010" "0001" "00000"; // 42 + 1
    constexpr auto c = "0000" "111111111111" "110" "0001" "000"; // 35 + 1
    constexpr auto d = "0000" "111111111111" "011" "0001" "000"; // 32 + 1
    const Case cases[]{
        {5, 960, 49, 928, a}, {6, 960, 49, 928, a}, {7, 1024, 49, 928, a},
        {8, 768, 43, 736, b}, {9, 768, 43, 736, b}, {10, 512, 36, 460, c},
        {11, 384, 33, 364, d}, {12, 384, 33, 364, d},
    };
    for (auto [index, length, bands, start, sections] : cases) {
        // M/S at the two endpoints of the last band. I0 = (+0.5,-0.5),
        // I1 = (-1,0). Book 1 uses a single '1' for each zero quad.
        const std::string header = length <= 512 ? "00110" : "00111";
        const auto quads = (length - start) / 4;
        const auto tracks = std::string(sections) + "01111" + std::string(quads - 2, '1') + "01011" "011000000"
                          + sections + "01000" + std::string(quads - 1, '1') + "011001000";
        const auto bits = header + std::bitset<6>(bands).to_string() + "10" + tracks;
        const auto pair = [index](const std::string& input) { return decode(pack(input), index, 48000, 1); };
        const auto s = pair(bits);
        CHECK(s.error.empty() && s.consumed_bits == bits.size());
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto& lines = s.lines[ch];
            CHECK(s.max_sfb[ch] == bands && lines.size() == length);
            CHECK(lines[start] == (ch == 0 ? -0.5 : 1.5) && lines.back() == -0.5);
            CHECK(std::count(lines.begin(), lines.end(), 0.) == length - 2);
        }
        reject(pair(header + std::bitset<6>(bands + 1).to_string() + "10" + tracks));
        if (length <= 512) reject(pair("00111" + bits.substr(5))); // Reserved transform.
    }
}

void mixed_windows() {
    // 1920 = (480 + 480) + 960. The first two windows form one group.
    // Only one grouping bit is present. Both section headers precede the
    // spectra, with 3-bit then 5-bit lengths. The first window of band 0
    // is silent. Deltas +4, +4 apply to band 1 and the next group's band 0.
    const std::string layout = "0" "10" "11" "000010" "000001" "1";
    const std::string data = "0001001" "000100000" "1" "01110" "01000" "01100" "01011"
                             "01100100" "000101" "000101" "0";
    const std::vector<unsigned> lengths{480, 480, 960};
    const auto bits = "00" + layout + data;
    const auto mono = decode(pack(bits), 0);
    CHECK(mono.error.empty() && mono.consumed_bits == bits.size());
    CHECK(mono.block_lengths[0] == lengths);
    const auto& x = mono.lines[0];
    CHECK(x.size() == 1920 && std::count(x.begin(), x.end(), 0.) == 1916);
    CHECK(x[481] == 1 && x[4] == -2 && x[487] == 2 && x[963] == -4);

    // SAP time prediction falls back to frequency on a max_sfb change.
    // Group 0 has alpha=2 for both bands and windows. Group 1 starts at 1.
    const std::string silent = "0000001" "000000000" "01100100" "0";
    const auto paired = "001" + layout + "1111" "0101" "0100" + data + silent;
    const auto s = decode(pack(paired), 0, 48000, 1);
    CHECK(s.error.empty() && s.consumed_bits == paired.size());
    for (unsigned ch = 0; ch < 2; ++ch) {
        CHECK(s.block_lengths[ch] == lengths && s.lines[ch].size() == x.size());
        for (unsigned i = 0; i < x.size(); ++i) {
            const double gain = i < 960 ? 0.2 : 0.1;
            CHECK(std::abs(s.lines[ch][i] - x[i] * (ch ? 1 - gain : 1 + gain)) < 1e-13);
        }
    }
    const auto bytes = pack(paired);
    for (std::size_t n = 0; n < bytes.size(); ++n) reject(decode(Bytes(bytes).first(n), 0, 48000, 1));

    // Reverse the window transition. Both groups have one band, so the
    // second group predicts alpha=2+1 despite the change from 768 to 96.
    const std::string reverse =
        "001" "0" "11" "00" "000001" "0001" "1111111" "1111" "0101" "0100"
        "000100000" "0001000" "01110" "1111111" "01100" "01100100" "1" "0"
        "000000000" "0000000" "01100100" "0";
    const auto t = decode(pack(reverse), 3, 48000, 1);
    CHECK(t.error.empty() && t.consumed_bits == reverse.size());
    const std::vector<unsigned> reverse_lengths{768, 96, 96, 96, 96, 96, 96, 96, 96};
    for (unsigned ch = 0; ch < 2; ++ch) {
        CHECK(t.block_lengths[ch] == reverse_lengths && t.lines[ch].size() == 1536);
        CHECK(std::abs(t.lines[ch][1] - (ch ? 0.8 : 1.2)) < 1e-13);
        CHECK(std::abs(t.lines[ch][1443] - (ch ? 0.7 : 1.3)) < 1e-13);
    }
}

void independent_windows() {
    // 512 lines, L = two 256s, R = four 128s grouped as 3+1.
    const std::string bits = "000" "0" "01" "00001" "1" "0" "00" "0001" "110"
                             "0001000" "01110" "01011" "01100100" "0"
                             "0001000" "0001000" "01111" "01001" "1" "01101" "01101100" "000100" "0";
    const auto s = decode(pack(bits), 10, 48000, 1);
    CHECK(s.error.empty() && s.consumed_bits == bits.size());
    CHECK(s.block_lengths[0] == std::vector<unsigned>(2, 256));
    CHECK(s.block_lengths[1] == std::vector<unsigned>(4, 128));
    const auto& l = s.lines[0];
    const auto& r = s.lines[1];
    CHECK(l.size() == 512 && std::count(l.begin(), l.end(), 0.) == 510 && l[1] == 1 && l[259] == -1);
    CHECK(r.size() == 512 && std::count(r.begin(), r.end(), 0.) == 509);
    CHECK(r[0] == 4 && r[129] == -4 && r[386] == 2);
}

void stereo_groups() {
    // Two separate 1024 windows. I0 has a unit coefficient at bins 1,5,9
    // in both groups. I1 is silent. Mask 01/11 leaves the first pair of
    // group 0 unused. SAP deltas are +2, +1, +1 in transmission order.
    const std::string layout = "001" "0" "11" "11" "000011" "0";
    const std::string tracks =
        "000100010" "000100010" "011100111001110" "011100111001110" "01100100" "11111" "0"
        "000000010" "000000010" "01100100" "0";
    struct Case {
        const char* params;
        std::array<double, 6> left, right;
    };
    const Case cases[]{
        {"01" "101" "010", {1, 1, 1, 1, 1, 1}, {1, 0, 1, 0, 1, 0}},
        {"110" "0111" "0" "0101" "0100" "0100", {1, 1, 1.2, 1.1, 1.1, 1.2}, {0, 0, 0.8, 0.9, 0.9, 0.8}},
        {"110" "0111" "1" "0101" "0100" "0100", {1, 1, 1.2, 1.1, 1.1, 1.3}, {0, 0, 0.8, 0.9, 0.9, 0.7}},
    };
    for (const auto& c : cases) {
        const auto bits = layout + c.params + tracks;
        const auto s = decode(pack(bits), 13, 44100, 1);
        CHECK(s.error.empty() && s.consumed_bits == bits.size());
        for (unsigned ch = 0; ch < 2; ++ch) {
            CHECK(s.block_lengths[ch] == std::vector<unsigned>(2, 1024));
            CHECK(s.lines[ch].size() == 2048);
            for (unsigned i = 0; i < 6; ++i) {
                const auto bin = (i / 3) * 1024 + (i % 3) * 4 + 1;
                CHECK(std::abs(s.lines[ch][bin] - (ch ? c.right[i] : c.left[i])) < 1e-13);
            }
        }
    }
}

void partial_band_limits() {
    // B.6 and B.7. All windows share one group, including across the
    // middle of a 16-window frame. Only the final band uses book 1.
    struct Case {
        unsigned index, windows, length, last_start;
        const char* transform;
        const char* max_sfb;
        const char* skip;
    };
    const Case cases[]{
        {5, 2, 480, 460, "10", "100100", "111111111111110"},
        {7, 4, 256, 224, "01", "10100", "111111100"},
        {5, 4, 240, 224, "01", "10100", "111111100"},
        {8, 4, 192, 172, "01", "10010", "111111010"},
        {13, 16, 128, 112, "00000", "1110", "111101"},
        {0, 16, 120, 112, "00000", "1110", "111101"},
        {3, 16, 96, 80, "00000", "1100", "111011"},
    };
    for (const auto& c : cases) {
        const auto quads = c.windows * (c.length - c.last_start) / 4;
        const auto bits = std::string("00") + c.transform + c.max_sfb + std::string(c.windows - 1, '1')
                        + "0000" + c.skip + "0001000" "01111" + std::string(quads - 2, '1')
                        + "01011" "01100100" "0";
        const auto s = decode(pack(bits), c.index);
        CHECK(s.error.empty() && s.consumed_bits == bits.size());
        CHECK(s.block_lengths[0] == std::vector<unsigned>(c.windows, c.length));
        const auto& lines = s.lines[0];
        CHECK(lines.size() == c.windows * c.length);
        CHECK(lines[c.last_start] == 1 && lines.back() == -1);
        CHECK(std::count(lines.begin(), lines.end(), 0.) == c.windows * c.length - 2);
    }
    // Sixteen distinct groups. A reserved codebook in the last section
    // invalidates the whole track, even when earlier groups are silent.
    std::string separate = "0000000" "0001" "000000000000000";
    for (unsigned i = 0; i < 15; ++i) separate += "0000000";
    const auto last = decode(pack(separate + "0001000" "01111" "01100100" "0"));
    CHECK(last.error.empty() && last.lines[0].size() == 2048 && last.lines[0][1920] == 1);
    reject(decode(pack(separate + "1100000" "01111" "01100100" "0")));
    reject(decode(pack("00" "00" "1111" "111" "0000" "111111000" "01100100" "0"), 10)); // 15 > 14.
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
    CHECK(s.error.empty() && s.consumed_bits == 378 && s.max_sfb[0] == 11 && s.lines[0].size() == 2048);
    for (unsigned i = 0; i < std::size(q); ++i) {
        const double expected = std::copysign(std::pow(std::abs(q[i]), 4. / 3.), q[i])
                              * std::pow(2., (scale[i / 4] - 100) / 4.);
        CHECK(std::abs(expected - s.lines[0][i]) <= std::abs(expected) * 1e-13);
    }
    CHECK(std::count(s.lines[0].begin() + std::size(q), s.lines[0].end(), 0.) == 2048 - std::size(q));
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
        CHECK(s.error.empty() && s.consumed_bits == 61 && s.max_sfb[0] == bands);
        CHECK(s.lines[0].size() == length && s.lines[0].back() == -0.5);
        CHECK(std::count(s.lines[0].begin(), s.lines[0].end(), 0.) == length - 1);
    }
    reject(decode(c, 1));
    reject(decode(b, 3));

    // Books 1,0,1,1,0,1. Bands 0 and 3 are coded silent. Only band 5
    // consumes a scale difference (+4) relative to the first active band.
    constexpr std::uint8_t gaps[]{0x23, 0x08, 0x00, 0x02, 0x10, 0x00, 0x82, 0xea, 0x59, 0x05, 0x00};
    const auto s = decode(gaps);
    CHECK(s.error.empty() && s.consumed_bits == 81 && s.max_sfb[0] == 6);
    CHECK(s.lines[0][9] == 1 && s.lines[0][21] == -2);
    CHECK(std::count(s.lines[0].begin(), s.lines[0].end(), 0.) == 2046);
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
        {0x80}, {0x40}, // A-SPX, SSF.
    };
    for (const auto& data : invalid) reject(decode(data));
    constexpr std::uint8_t mono[]{0x20, 0, 0};
    reject(decode(mono, 14));
    const Ac4Frame frame{.sample_rate = 48000, .frame_rate_index = 13};
    reject(decode_asf(frame, {.sample_rate = 48000, .channel_mode = 11}, mono));
    reject(decode_asf(frame, {.sample_rate = 48000, .substream_version = 1, .channel_mode = 1}, mono));
    reject(decode_asf(frame, {.sample_rate = 48000}, mono));
    reject(decode_asf(frame, {.sample_rate = 96000, .channel_mode = 0}, mono));
    reject(decode_asf(frame, {.hsf_substream = 1, .sample_rate = 48000, .channel_mode = 0}, mono));
}
} // namespace

int main() try {
    mono();
    stereo();
    multichannel_matrices();
    multichannel_pairs();
    multichannel_groups();
    additional_sap();
    noise_fill();
    noise_sequence_and_range();
    high_frame_rates();
    mixed_windows();
    independent_windows();
    stereo_groups();
    partial_band_limits();
    codebooks();
    band_limits();
    invalid_data();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
