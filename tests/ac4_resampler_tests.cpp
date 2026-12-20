// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/resampler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <stdexcept>
#include <string>

namespace {
using ooa::ac4::FrameClock;
using ooa::ac4::Resampler;
using Signal = std::vector<float>;
using std::numbers::pi;

void check(bool ok, const char* what, unsigned index) {
    if (!ok) throw std::runtime_error("index " + std::to_string(index) + ": " + what);
}

// Part 1 Table 83 and Part 2 Table 47. Give each frame its own expected
// output count, independent of the clock and the selected filter bank.
struct Rate {
    unsigned index, fps_num, fps_den, block;
    std::array<unsigned, 5> samples;

    double input_rate() const { return static_cast<double>(block) * fps_num / fps_den; }
    ooa::Ac4Frame frame(unsigned seq) const {
        return {.sequence_counter = seq, .sample_rate = 48000, .frame_rate_index = index,
                .frame_rate_num = fps_num, .frame_rate_den = fps_den};
    }
};
constexpr std::array<unsigned, 5> fixed(unsigned n) { return {n, n, n, n, n}; }
constexpr Rate rates[]{
    {0, 24000, 1001, 1920, fixed(2002)}, {1, 24, 1, 1920, fixed(2000)},
    {2, 25, 1, 2048, fixed(1920)}, {3, 30000, 1001, 1536, {1601, 1602, 1601, 1602, 1602}},
    {4, 30, 1, 1536, fixed(1600)}, {5, 48000, 1001, 960, fixed(1001)},
    {6, 48, 1, 960, fixed(1000)}, {7, 50, 1, 1024, fixed(960)},
    {8, 60000, 1001, 768, {800, 801, 801, 801, 801}}, {9, 60, 1, 768, fixed(800)},
    {10, 100, 1, 512, fixed(480)}, {11, 120000, 1001, 384, {400, 400, 401, 400, 401}},
    {12, 120, 1, 384, fixed(400)}
};

Signal convert(Rate r, unsigned channels, const Signal& input, unsigned start) {
    Resampler resampler(r.index, channels);
    FrameClock clock;
    Signal result;
    unsigned pending = 0;
    const auto append = [&](const Signal& out) {
        check(out.size() == pending * channels, "delayed output count", r.index);
        result.insert(result.end(), out.begin(), out.end());
    };
    const auto stride = r.block * channels;
    for (unsigned i = 0; i < input.size() / stride; ++i) {
        const auto seq = (start - 1 + i) % 1020 + 1;
        const auto slot = clock.advance(r.frame(seq));
        const auto phase = (start + i) % 5;
        check(slot.phase == phase && slot.samples == r.samples[phase], "frame clock", r.index);
        append(resampler.push(std::span(input).subspan(i * stride, stride), slot, false));
        pending = slot.samples;
    }
    append(resampler.finish());
    check(resampler.finish().empty(), "extra tail", r.index);
    return result;
}

// Drive both channels in quadrature. The complex error includes amplitude,
// phase, alias and image errors. Only the outer boundaries need settling.
double tone(Rate r, double hz) {
    constexpr unsigned start = 1018;
    const unsigned first = (start % 5) * r.block;
    const double omega = 2 * pi * hz;
    Signal input(2 * 7 * r.block);
    for (unsigned i = 0; i < input.size() / 2; ++i) {
        const double a = omega * (first + i) / r.input_rate();
        input[2 * i] = static_cast<float>(std::cos(a));
        input[2 * i + 1] = static_cast<float>(std::sin(a));
    }
    const auto pcm = convert(r, 2, input, start);
    unsigned first_out = 0;
    for (unsigned p = 0; p < start % 5; ++p) first_out += r.samples[p];
    double peak = 0;
    for (unsigned i = 72; i + 72 < pcm.size() / 2; ++i) {
        const double a = omega * (first_out + i) / 48000;
        const double x = hz >= 24000 ? 0. : std::cos(a);
        const double y = hz >= 24000 ? 0. : std::sin(a);
        peak = std::max(peak, std::hypot(pcm[2 * i] - x, pcm[2 * i + 1] - y));
    }
    return peak;
}

void response(Rate r) {
    double pass = 0, stop = 0;
    for (int hz : {0, 997, 10000, 19000, 20000}) pass = std::max(pass, tone(r, hz));
    if (r.input_rate() > 48000)
        for (int hz : {24000, 24250, 24800, 25200, 25600}) stop = std::max(stop, tone(r, hz));
    std::printf("index %u at %.5f Hz: pass peak error %.3g", r.index, r.input_rate(), pass);
    if (stop > 0.) std::printf(", alias peak %.3f dB", 20 * std::log10(stop));
    std::puts("");
    check(pass < 1e-5 && stop < 1e-5, "tone error", r.index);
}

// A pulse exactly at a five-frame boundary is on both time grids. Its
// response straddles the preceding and following intervals without delay.
void impulse(Rate r) {
    Signal input(6 * r.block);
    input[5 * r.block] = 1;
    const auto pcm = convert(r, 1, input, 1015);
    unsigned centre = 0;
    for (auto n : r.samples) centre += n;
    const double nyquist = std::min(48000., r.input_rate()) / 2;
    const double gain = (20000. + nyquist) / r.input_rate();
    check(std::abs(pcm[centre] - gain) < 1e-5, "impulse gain", r.index);
    check(pcm[centre - 1] > .01, "lookahead", r.index);
    for (unsigned i = 1; i < 72; ++i)
        check(std::abs(pcm[centre + i] - pcm[centre - i]) < 1e-7, "impulse symmetry", r.index);
}

void splices(Rate r) {
    // A zero starts a fresh signal but inherits the phase. Its nonzero
    // successor may jump to a different phase while retaining FIR history.
    FrameClock clock;
    Resampler joined(r.index, 1), isolated(r.index, 1);
    constexpr unsigned sequences[]{4, 0, 0, 9, 10};
    constexpr unsigned phases[]{4, 0, 1, 4, 0};
    for (unsigned i = 0; i < 5; ++i) {
        const unsigned seq = sequences[i], p = phases[i];
        const auto slot = clock.advance(r.frame(seq));
        check(slot.phase == p && slot.samples == r.samples[p], "splice phase", r.index);
        Signal input(r.block);
        for (unsigned k = 0; k < r.block; ++k)
            input[k] = static_cast<float>(std::cos(2 * pi * 9000 * k / r.input_rate()));
        const auto out = joined.push(input, slot, !seq);
        if (i) {
            const unsigned last = phases[i - 1];
            check(out.size() == r.samples[last], "splice length", r.index);
            unsigned offset = 0;
            for (unsigned j = 0; j < last; ++j) offset += r.samples[j];
            for (unsigned k = 72; k + 72 < out.size(); ++k) {
                const double time = (offset + k) / 48000. - last * r.block / r.input_rate();
                check(std::abs(out[k] - std::cos(2 * pi * 9000 * time)) < 1e-5, "splice timing", r.index);
            }
        }
        if (!seq) {
            check(out == isolated.finish(), "pre-splice leakage", r.index);
            isolated = Resampler(r.index, 1);
        }
        const auto reference = isolated.push(input, {p, r.samples[p]}, false);
        if (seq) check(out == reference, "post-splice leakage", r.index);
    }
    check(joined.finish() == isolated.finish(), "splice tail", r.index);
}
} // namespace

int main() {
    for (const auto& r : rates) {
        response(r);
        impulse(r);
        splices(r);
    }
}
