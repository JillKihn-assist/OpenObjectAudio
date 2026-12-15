// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/lbr_tones.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::dts::lbr;
using std::numbers::pi;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

std::vector<std::uint8_t> pack(std::string_view bits) {
    std::vector<std::uint8_t> bytes((bits.size() + 7) / 8);
    for (std::size_t i = 0; i < bits.size(); ++i)
        if (bits[i] == '1') bytes[i / 8] |= 1u << (i % 8);
    return bytes;
}

void groups_and_envelopes() {
    // Table 9-17 bit order: slot skips, frequency step, main channel,
    // level 10, phase, absent secondaries and remaining slot skips.
    constexpr const char* groups[]{
        "0011111" "0111100"                 "000" "001000" "000" "0000" "111",
        "111111"  "001100111"               "100" "001000" "100" "0000" "11",
        "1010"    "0100001010010"           "010" "001000" "010" "0000" "1010",
        "1010"    "00110000101011000"       "110" "001000" "110" "0000" "1010",
        ""        "01000001010001101010000" "001" "001000" "001" "0000" "011010"
    };
    constexpr unsigned starts[]{48, 46, 38, 38, 22};
    // Scale factors 4,10,16,22,28,45. The last level continues the
    // Table 9-41 octave sequence through the measured upper limit, 55.
    constexpr double levels[]{304, 2432, 19456, 155648, 56492032};
    const std::string scales = "001000010100000010011010001110101101";
    const auto scale_bytes = pack(scales);

    for (bool scaled : {false, true}) {
        std::string payload = scaled ? scales : "";
        Chunks combined{}, separate{};
        std::array<std::vector<std::uint8_t>, 5> split;
        if (scaled) separate[14] = scale_bytes;
        for (unsigned i = 0; i < 5; ++i) {
            payload += groups[4 - i];
            split[i] = pack(groups[i]);
            separate[(scaled ? 23 : 17) + i] = split[i];
        }
        const auto bytes = pack(payload);
        combined[scaled ? 22 : 16] = bytes;
        Tones a, b;
        std::vector<float> x(5 * 4096), y(x.size());
        for (unsigned frame = 0; frame < 4; ++frame) {
            a.decode(frame ? Chunks{} : combined, 5, x);
            b.decode(frame ? Chunks{} : separate, 5, y);
            CHECK(x == y);
            for (unsigned ch = 0; ch < 5; ++ch) {
                // Each tone is half a bin above 4,8,16,32 or 64. Thus
                // successive blocks rotate by a quarter turn.
                const unsigned length = 4u << ch;
                const double amplitude = scaled ? levels[ch] : 9.5;
                for (unsigned t = 0; t < 32; ++t) {
                    const auto n = 32 * frame + t;
                    const auto lines = std::span(x).subspan(ch * 4096 + t * 128, 128);
                    if (n < starts[ch] || n >= starts[ch] + length - 1) {
                        CHECK(std::ranges::all_of(lines, [](float s) { return s == 0; }));
                        continue;
                    }
                    const auto i = n - starts[ch] + 1;
                    const auto envelope = std::pow(std::sin(pi * i / length), 2);
                    const auto phase = (5 - double(ch)) * pi / 4 - i * pi / 2;
                    const auto expected = 4.7012 * amplitude * envelope * std::sin(phase);
                    CHECK(std::abs(lines[4u << ch] - expected) < 3e-7 * amplitude);
                }
            }
        }
    }
}

void secondary_phase() {
    // Table 9-59 repeats dAmp in the first rows of dPH. FFmpeg 9.1 CLI
    // matched these eight 5.1 vectors to isolated right-channel tones at
    // level 38 and encoded phase (-offset mod 8) within 4e-8 PCM units.
    constexpr const char* code[]{"01", "00", "1000", "1011", "101010", "10100", "1001", "11"};
    const auto scales = pack("101001101001101001101001101001101001");
    for (unsigned offset = 0; offset < 8; ++offset) {
        // f=320, FL level=2+37, phase 0. FR present with dAmp=1.
        const auto group = pack(std::string("011011000101000" "000" "000" "000" "1" "00") +
                                code[offset] + "000" "011010");
        Chunks chunks{};
        chunks[14] = scales;
        chunks[21] = group;
        Tones decoder;
        std::vector<float> lines(5 * 1024);
        decoder.decode(chunks, 5, lines);
        auto copy = decoder;
        if (offset == 4) {
            // Equivalent escaped symbols. FFmpeg 9.1 CLI gives identical PCM
            // with literal widths of 1 + the transmitted three-bit value.
            const auto literals = pack(
                "010000010100101" "001" "10011" "101000" // distance code 25 + suffix
                "000" "001001001111" "100" "01" "000"  // main channel, level 2, phase
                "1" "011111" "000" "1" "101011" "010" "001" // dAmp=1, dPh=4
                "000" "010000010100101" "000" "0");
            auto escaped = chunks;
            escaped[21] = literals;
            Tones alternate;
            std::vector<float> check(lines.size());
            alternate.decode(escaped, 5, check);
            CHECK(check == lines);
        }
        decoder.decode({}, 5, lines);
        // Envelope peak at 22 + 31. Check both quadratures at bins 9,10.
        constexpr unsigned k = (53 - 32) * 32 + 10;
        const auto phase = (1 + offset) * pi / 4;
        CHECK(std::abs(lines[k] - 220672 * 3.94525 / std::sqrt(2.)) < .05);
        CHECK(std::abs(lines[k + 1024] - 155648 * 3.94525 * std::sin(phase)) < .05);
        CHECK(std::abs(lines[k + 1023] - 155648 * 3.94525 * std::cos(phase)) < .05);
        // A repeated AU on the copy adds complementary half-envelopes.
        std::vector<float> repeated(lines.size());
        copy.decode(chunks, 5, repeated);
        for (unsigned i = 0; i < 32; ++i) {
            const unsigned bin = i * 32 + 10;
            if (i < 22) CHECK(repeated[bin] == lines[bin]);
            else CHECK(std::abs(repeated[bin] - lines[k]) < .1);
        }
    }
}

void embedded_secondary() {
    // Coded slot 4 leads the tone. The mix pair has only a secondary
    // response in slot 0, one level quieter and half a turn behind.
    const auto scales = pack("101001101001101001101001101001101001");
    const auto group = pack("011011000101000" "001" "000" "000" "1" "00" "101010" "000" "011010");
    Chunks chunks{};
    chunks[14] = scales;
    chunks[21] = group;
    Tones all, mix;
    std::vector<float> full(5 * 1024), pair(2 * 1024);
    for (unsigned au = 0; au < 3; ++au) {
        all.decode(chunks, 5, full);
        mix.decode(chunks, 5, pair, Mix::embedded_stereo);
        CHECK(std::equal(pair.begin(), pair.end(), full.begin()));
        CHECK(std::any_of(pair.begin(), pair.begin() + 1024, [](float v) { return v != 0; }));
        CHECK(std::all_of(pair.begin() + 1024, pair.end(), [](float v) { return v == 0; }));
        chunks = {};
    }
}

void boundaries() {
    std::array<float, 1024> lines{};
    Chunks chunks{};
    // Mono, f=1, Table 9-18 five-bit literal amplitude 21.
    const auto valid = pack("011011001" "00100100111100110101" "000" "011010");
    chunks[21] = valid;
    Tones{}.decode(chunks, 1, lines);
    CHECK(std::abs(lines[22 * 32] - 431 * 0.00240763666390 * 4.03189 * std::sin(39 * pi / 32)) < 1e-6);

    auto reject = [&](Bytes bytes) {
        chunks[21] = bytes;
        try {
            Tones{}.decode(chunks, 1, lines);
        } catch (std::string_view) {
            return;
        }
        throw std::runtime_error("invalid tonal data accepted");
    };
    reject(Bytes(valid).first(3)); // incomplete amplitude
    reject(pack("010000010100101101001101" "000000011010")); // distance code 44
    reject(pack("0100000100011010011" "000000011010")); // bin 27 + 5 outside 32 bins
    const auto high = pack("111111111111111111111111111111111111");
    chunks[14] = high;
    reject(valid);
}
} // namespace

int main() {
    groups_and_envelopes();
    secondary_phase();
    embedded_secondary();
    boundaries();
}
