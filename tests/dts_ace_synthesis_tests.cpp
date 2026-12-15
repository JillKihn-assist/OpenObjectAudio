// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_stream.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa::dts::ace;
using std::numbers::pi;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Independent reference for Tables 9-117 to 9-120: embed the band in
// complete transforms and sum the signed rows in the time domain.
int sign(unsigned n, unsigned row, unsigned column) {
    unsigned parity = 0;
    while (n > 1) {
        parity ^= (row ^ (row >> 1)) & (column / (n / 2));
        row >>= 1;
        n >>= 1;
    }
    return parity & 1 ? -1 : 1;
}

void verify_shape(unsigned first, unsigned size, unsigned before, unsigned after) {
    std::vector<float> band(size);
    Plane time{};
    const unsigned n = 1024 / before, m = 1024 / after;
    for (unsigned i = 0; i < size; ++i) {
        band[i] = static_cast<float>(int(i * 23 % 71) - 35) / 64;
        const unsigned block = i / (size / before);
        const unsigned bin = first / before + i % (size / before);
        for (unsigned t = 0; t < n; ++t)
            time[block * n + t] += band[i] * static_cast<float>(sign(n, t, bin));
    }
    reshape(band, first, before, after);
    for (unsigned i = 0; i < size; ++i) {
        const unsigned block = i / (size / after);
        const unsigned bin = first / after + i % (size / after);
        double sum = 0;
        for (unsigned t = 0; t < m; ++t)
            sum += sign(m, bin, t) * double(time[block * m + t]);
        check(std::abs(sum / std::sqrt(n * m) - band[i]) < 1e-6, "ACE time-frequency reshape");
    }
}

// Every frequency line contributes a cosine over its block and two
// mirrored tails. Accumulate these on an absolute clock, independently
// of the FFT, in-place overlap and pending-frame representation.
void add_line(std::span<double> pcm, int start, int n, int prev, int next, int bin, double value) {
    const int left = std::min(n, prev) / 2, right = std::min(n, next) / 2;
    const auto window = [](int i, int half) {
        const double x = (i + .5) * pi / (2 * half);
        return std::sin(pi / 4 * (1 - std::cos(x)));
    };
    for (int t = -left; t < n + right; ++t) {
        if (start + t < 0 || start + t >= static_cast<int>(pcm.size())) continue;
        const auto phase = pi / n * (n + t + .5) * (bin + .5);
        const double weight = t < left ? window(t + left, left)
                            : t >= n - right ? window(n + right - 1 - t, right) : 1.;
        pcm[static_cast<unsigned>(start + t)] += value * std::sqrt(2. / n) * std::cos(phase) * weight;
    }
}

struct Frame {
    int n;
    unsigned lag, filter;
    bool deemphasis;
};

// Convolve a contiguous, double-precision timeline with the signalled
// predictor before applying the independent one-pole output filter.
void restore(std::vector<double>& pcm, std::span<const Frame> frames) {
    Frame last{};
    std::vector<double> output(pcm.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto now = frames[i];
        const double diff = std::abs(tables::lts[now.filter][0] - tables::lts[last.filter][0]);
        const double alpha = now.lag != last.lag ? 2 : diff >= .5 ? 2.5 : diff >= .25 ? 2 : 1.75;
        for (int j = 0; j < 1024; ++j) {
            const auto t = i * 1024 + static_cast<unsigned>(j);
            const double fade = j < 102 ? std::pow(std::sin(pi * (j + .5) / 204), alpha) : 1.;
            const auto add = [&](Frame f, double weight) {
                if (!f.lag) return;
                for (int tap = -2; tap <= 2; ++tap) {
                    const auto distance = static_cast<unsigned>(static_cast<int>(f.lag) + tap);
                    if (t >= distance)
                        pcm[t] += pcm[t - distance] * tables::lts[f.filter][std::abs(tap)] * weight;
                }
            };
            add(last, 1 - fade);
            add(now, fade);
            output[t] = pcm[t];
            if (now.deemphasis && (j || last.deemphasis)) output[t] += .85 * output[t - 1];
        }
        last = now;
    }
    pcm = std::move(output);
}

void verify_synthesis(unsigned rate, bool filtering) {
    std::array frames{
        Frame{1024, 3, 11, true}, Frame{1024, 3, 12, true}, Frame{128, 1022, 28, true},
        Frame{128, 1022, 1, false}, Frame{1024, 1022, 16, true}, Frame{128, 0, 0, true}
    };
    if (!filtering)
        for (auto& f : frames) f = {f.n, 0, 0, false};
    const auto& config = tables::bands(rate);
    std::array<std::vector<double>, 2> expected;
    std::array<std::vector<float>, 2> actual;
    for (auto& p : expected) p.resize(frames.size() * 1024);
    Synthesis state;
    for (unsigned i = 0; i <= frames.size(); ++i) {
        Stream stream;
        stream.rate = rate;
        stream.channels = stream.active = 2;
        stream.short_frame = state.short_frame;
        if (i < frames.size()) {
            const auto f = frames[i];
            stream.short_frame = f.n == 128;
            stream.deemphasis = f.deemphasis;
            stream.lag = f.lag;
            for (int k = 0; k < 3; ++k)
                stream.coefficients[static_cast<unsigned>(k)] = static_cast<float>(tables::lts[f.filter][k]);
            const unsigned n = static_cast<unsigned>(f.n);
            const unsigned blocks = 1024 / n;
            for (unsigned block = 0; block < blocks; ++block) {
                const auto start = i * 1024 + block * n;
                const auto prev = block || !i ? f.n : frames[i - 1].n;
                const auto next = block + 1 < blocks || i + 1 == frames.size() ? f.n : frames[i + 1].n;
                for (unsigned ch = 0; ch < 2; ++ch) {
                    for (const unsigned b : {0u, 6u, 15u, 20u, 21u}) {
                        const auto width = config.size[b] / blocks;
                        const auto bin = (b + ch + 13 * block + i) % width;
                        const float value = (ch ? -.625f : .75f) / static_cast<float>(block + 1);
                        stream.spectra[ch][config.boundary[b] + block * width + bin] = value;
                        add_line(expected[ch], static_cast<int>(start), f.n, prev, next,
                                 static_cast<int>(config.boundary[b] / blocks + bin), value);
                    }
                }
            }
        }
        std::array<Plane, 2> pcm;
        check(synthesize(stream, state, pcm) == (i != 0), "one frame ACE delay");
        if (i)
            for (unsigned ch = 0; ch < 2; ++ch)
                actual[ch].insert(actual[ch].end(), pcm[ch].begin(), pcm[ch].end());
    }
    for (unsigned ch = 0; ch < 2; ++ch) {
        if (filtering) restore(expected[ch], frames);
        for (std::size_t i = 0; i < expected[ch].size(); ++i)
            check(std::abs(actual[ch][i] - expected[ch][i]) < 2e-6, "ACE synthesis timeline");
    }
}

void verify_holes() {
    Stream stream;
    stream.channels = 2;
    stream.first = 1;
    stream.short_frame = stream.thf = true;
    stream.lognorm[1].fill(-32);
    stream.lognorm[1][0] = 0;
    stream.alloc[0] = 4;
    stream.spectra[1][5] = 1;
    auto reference = stream;
    reference.thf = false;
    // With one line per time slice and 1/2 bit per line, fill amplitude
    // is 1/(2 sqrt(8)); normalising the band divides by sqrt(1+7/32).
    for (unsigned i = 0; i < 8; ++i)
        reference.spectra[1][i] = i == 5 ? std::sqrt(32.f / 39)
                                           : (reference.random() < .5f ? -1.f : 1.f) / std::sqrt(39.f);
    Synthesis a, b;
    check(!synthesize(stream, a, {}) && !synthesize(reference, b, {}), "ACE THF startup");
    check(stream.seed == reference.seed, "noise only for empty active slices");
    Stream silence;
    silence.channels = 2;
    silence.short_frame = true;
    auto other = silence;
    std::array<Plane, 2> x, y;
    check(synthesize(silence, a, x) && synthesize(other, b, y), "ACE THF output");
    for (unsigned n = 0; n < 1024; ++n)
        check(x[0][n] == 0 && std::abs(x[1][n] - y[1][n]) < 1e-7f, "ACE THF norm or channel");
}

// Analyse an isolated sound with the full 2N-sample MDCT. Its first
// and last half-blocks are silent, so no spectra outside this interval
// are needed for exact reconstruction.
void verify_round_trip() {
    constexpr int n = 1024;
    std::array<double, n * 3> input{};
    for (int t = n / 2; t < 5 * n / 2; ++t)
        input[static_cast<unsigned>(t)] = .5 * std::sin(2 * pi * 500 * t / 48000) +
                                          .25 * std::cos(2 * pi * 1250 * t / 48000);
    Synthesis state;
    std::array<Plane, 1> pcm;
    double energy = 0, error = 0;
    for (int f = 0; f <= 3; ++f) {
        Stream stream;
        if (f < 3) {
            std::array<double, n> spectral{};
            for (int t = 0; t < 2 * n; ++t) {
                const int index = f * n + t - n / 2;
                if (index < 0 || index >= 3 * n) continue;
                const double w = std::sin(pi / 2 * (t + .5) / n);
                const double x = input[static_cast<unsigned>(index)] * std::sin(pi / 2 * w * w);
                for (unsigned k = 0; k < n; ++k)
                    spectral[k] += x * std::cos(pi / n * (t + .5 + n / 2) * (k + .5));
            }
            for (unsigned k = 0; k < n; ++k)
                stream.spectra[0][k] = static_cast<float>(spectral[k] * std::sqrt(2. / n));
        }
        check(synthesize(stream, state, pcm) == (f > 0), "ACE round-trip delay");
        if (!f) continue;
        for (unsigned i = 0; i < n; ++i) {
            const auto expected = input[static_cast<unsigned>(f - 1) * n + i];
            const auto difference = expected - pcm[0][i];
            energy += expected * expected;
            error += difference * difference;
        }
    }
    check(error < energy * 1e-12, "ACE forward MDCT and synthesis disagree");
}
} // namespace

int main() {
    for (unsigned blocks : {1u, 2u, 4u, 8u, 16u}) {
        for (unsigned target : {1u, 8u}) {
            verify_shape(720, 208, blocks, target);
            if (blocks <= 8) verify_shape(24, 8, blocks, target);
        }
    }
    for (auto rate : {44100u, 48000u}) {
        verify_synthesis(rate, false);
        verify_synthesis(rate, true);
    }
    verify_holes();
    verify_round_trip();
}
