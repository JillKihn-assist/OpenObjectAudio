// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/ajoc_qmf.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace ooa::ac4;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

AjocFrame parse(std::string_view data, unsigned objects, AjocState& state) {
    std::vector<std::uint8_t> bytes((data.size() + 7) / 8);
    for (std::size_t i = 0; i < data.size(); ++i)
        if (data[i] == '1') bytes[i/8] |= 0x80 >> (i % 8);
    BitReader bits(bytes);
    CHECK(bits.limit(data.size()));
    auto frame = read_ajoc_matrix(bits, objects, state);
    CHECK(bits.remaining_bits() == 0);
    return frame;
}

void reject(std::string_view data, unsigned objects, AjocState& state) {
    try {
        (void)parse(data, objects, state);
    } catch (std::string_view) {
        return;
    }
    CHECK(false);
}

void matrices() {
    // Sparse rows with two data points, followed by an inactive object.
    // All six dry books have different codewords. DF wraps twice at 51.
    constexpr std::string_view bits =
        "000" "110" "10" "00000" "000000" "11101" "010000"
        "110" "1" "1" "10001" "110" "0" "1" "01000" "1"
        "1010110110110011" "11" "100" "1111" "0" "0"     // 50,0,50 and 30,30,30
        "1" "100" "11" "100" "0" "0" "11" "0"            // 49,1,49 and 25,26,26
        "100100" "101" "100" "1" "101" "0" "100";         // 60,59,60 -> 59,59,61
    AjocState state;
    for (std::size_t i = 0; i < bits.size(); ++i) reject(bits.substr(0, i), 3, state);
    const auto matrix = parse(bits, 3, state);
    CHECK(matrix.points.size() == 2);
    const auto& a = matrix.points[0];
    const auto& b = matrix.points[1];
    CHECK(a.start == 0 && a.length == 1 && b.start == 29 && b.length == 17);
    constexpr double step = 205. / 2048;
    for (unsigned sb = 0; sb < 64; ++sb) {
        const bool mid = sb >= 3 && sb < 14;
        CHECK(a.rows[0][0][sb] == (mid ? -50 : 50) * step);
        CHECK(b.rows[0][0][sb] == (mid ? -48 : 48) * step);
        CHECK(a.rows[0][4][sb] == 10 * step);
        CHECK(b.rows[0][4][sb] == (sb < 3 ? 0 : 2) * step);
        CHECK(a.rows[1][1][sb] == (mid ? 9 : 10) * step);
        CHECK(b.rows[1][1][sb] == (sb < 14 ? 9 : 11) * step);
        CHECK(b.rows[1][0][sb] == 0);
    }
    CHECK(a.rows[2] == AjocRow{} && b.rows[2] == AjocRow{});

    // A sparse omission predicts zero gain, so a +10 fine DT on input 2
    // reaches the same level as F0 index 60 on an explicitly coded input.
    const auto next = parse("000" "010" "01" "00000" "000000"
                            "110" "0" "1" "00100" "0" "1" "111100101" "0" "0", 3, state);
    CHECK(next.points[0].rows[1][2][0] == 10 * step);
    CHECK(next.points[0].rows[1][2][3] == 0);

    AjocState fresh;
    reject("001", 1, fresh); // Decorrelators.
    reject("000" "1" "11", 1, fresh);
    reject("000" "1" "10" "11111" "000000" "10000" "000000", 1, fresh);
    reject("000" "1" "00" "0", 1, fresh);
    const std::string header = "000" "1" "01" "00000" "000000" "111" "1" "1" "10000";
    reject(header + "0" "1" "11", 1, fresh); // No predictor.
    (void)parse(header + "1" "1010110110110011", 1, fresh);
    reject(header + "0" "1" "11", 1, fresh); // q = 50 + 1.
    reject("000" "1" "01" "00000" "000000" "111" "0" "1" "10000" "0" "1" "0", 1, fresh);
}

void impulse_clock() {
    // Every polyphase position travels through the full static 5.0 path.
    // The extra IMDCT half lies in the next push or the supplied tail.
    AjocState state;
    const auto frame = parse("000" "1" "01" "00000" "000000" "111" "1" "0" "1"
                             "0" "0" "0" "0" "1111", 1, state);
    const auto hold = parse("000" "1" "00" "0", 1, state);
    AjocQmf qmf(1);
    std::vector<float> in(2048 * 5);
    CHECK(qmf.push(in, frame).empty());
    constexpr double gain = 1.0009765625;
    for (unsigned phase = 0; phase < 64; ++phase) {
        std::fill(in.begin(), in.end(), 0);
        in[phase * 5 + 4] = 1;
        const auto out = phase == 63 ? qmf.finish(in) : qmf.push(in, hold);
        CHECK(out.size() == 2048);
        CHECK(std::abs(out[1024 + phase] - gain) < 1e-6);
        double energy = 0, moment = 0;
        for (unsigned i = 0; i < out.size(); ++i) {
            const double power = double(out[i]) * out[i];
            energy += power;
            moment += power * i;
        }
        CHECK(std::abs(moment / energy - (1024 + phase)) < 1e-6);
    }
    CHECK(qmf.finish(in).empty());
}

// The product of the two printed modulation matrices reduces to a real
// cosine sum. Grouping it by parameter band avoids any FFT or FIR state.
using Bands = std::array<double, 3>;
auto kernel() {
    std::array<Bands, 255> table{};
    for (unsigned i = 0; i < table.size(); ++i)
        for (int k = 0; k < 64; ++k)
            table[i][k < 3 ? 0 : k < 14 ? 1 : 2] +=
                std::cos(std::numbers::pi * (k + .5) * (i - 128.) / 64) / 64;
    return table;
}

void direct_sum() {
    // Three AUs, two objects, one discontinuation and one 64-slot ramp
    // extending through a frame with zero data points into the final tail.
    AjocState state;
    const auto first = parse("000" "11" "01" "00000" "000000"
                             "111" "1" "1" "10000" "110" "0" "1" "01000" "1"
                             "1111" "100100" "101" "100", 2, state);
    const auto second = parse("000" "01" "10" "00011" "000111" "11110" "111111"
                              "110" "0" "1" "01000" "1"
                              "10001010000" "100" "101" "1" "111100101" "111100101" "111100101", 2, state);
    const auto last = parse("000" "01" "00" "0", 2, state);
    struct Pulse { unsigned sample, channel; float amplitude; };
    constexpr Pulse pulses[]{
        {1024, 0, 1}, {1147, 0, -.5f}, {3071, 0, .25f}, {3072, 0, -.5f}, {3200, 0, 1},
        {1037, 1, -.5f}, {1222, 1, .25f}, {3045, 1, 1}, {3072, 1, -.5f}, {3294, 1, .5f},
        {3850, 1, -1}, {5072, 1, 1}, {5510, 1, .5f}, {7165, 1, -.5f},
    };
    std::array<std::vector<float>, 4> input;
    for (auto& block : input) block.resize(2048 * 5);
    for (auto p : pulses) input[p.sample / 2048][p.sample % 2048 * 5 + p.channel] = p.amplitude;
    AjocQmf qmf(2);
    CHECK(qmf.push(input[0], first).empty());
    const std::array out{qmf.push(input[1], second), qmf.push(input[2], last), qmf.finish(input[3])};

    const auto response = kernel();
    std::vector<double> expected(3 * 2048 * 2);
    for (int t = 0; t < 3 * 32 + 5; ++t) {
        const double fade = std::clamp((t - 34) / 8., 0., 1.);
        const double rise = std::max(0., (t - 61) / 64.);
        const double outside = 10 * (1 - 2 * fade + rise);
        const double middle = 9 * (1 - 2 * fade) + 10 * rise;
        for (auto p : pulses) {
            const int tap = 1312 + t * 64 + 63 - static_cast<int>(p.sample);
            if (tap < 0 || tap >= 640) continue;
            for (int j = 0; j < 640; ++j) {
                const int position = t * 64 + j - 289;
                if (position < 0 || position >= 3 * 2048) continue;
                const auto& b = response[static_cast<unsigned>(tap % 128 + j % 128)];
                const double mix = p.channel ? (b[0] + b[2]) * outside + b[1] * middle
                                             : (b[0] + b[1] + b[2]) * (10 * (1 - fade));
                expected[2 * static_cast<unsigned>(position) + p.channel] +=
                    double(p.amplitude) * ajoc::qwin[tap] * ajoc::qwin[j] * mix * (205. / 2048);
            }
        }
    }
    double error{};
    for (unsigned i = 0; i < expected.size(); ++i) {
        CHECK(out[i / 4096].size() == 4096);
        error = std::max(error, std::abs(out[i / 4096][i % 4096] - expected[i]));
    }
    CHECK(error < 1e-7);
    std::cout << "A-JOC direct modulation, maximum PCM error " << error << '\n';
}
} // namespace

int main() try {
    matrices();
    impulse_clock();
    direct_sum();
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
