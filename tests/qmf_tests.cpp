// SPDX-License-Identifier: Apache-2.0
#include "ooa/qmf.hpp"
#include OOA_TEST_ETSI_HEADER

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace {

using Pcm = std::array<double, 64>;
using Bands = std::array<std::complex<double>, 64>;
using Matrix = std::array<std::array<std::complex<double>, 128>, 64>;
using ooa::etsi_ts103420::prot64;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

double noise(std::uint32_t& state) {
    state = state * 1664525U + 1013904223U;
    return static_cast<double>(state) / 2147483648.0 - 1.0;
}

// Direct exponent in the printed matrix. Evaluated independently of FFT phases.
Matrix matrix(long double offset, long double scale) {
    Matrix result;
    for (int k = 0; k < 64; ++k) {
        for (int j = 0; j < 128; ++j) {
            const auto value = std::polar(scale,
                std::numbers::pi_v<long double> * (k + 0.5L) * (j + offset) / 64);
            result[k][j] = static_cast<std::complex<double>>(value);
        }
    }
    return result;
}

void compare_analysis(const std::vector<Pcm>& signal, double& worst) {
    static const auto m = matrix(-0.5L, 1.0L);
    auto window = prot64;
    ooa::QmfAnalysis analysis(window);
    window.fill(0);
    for (int slot = 0; slot < static_cast<int>(signal.size()); ++slot) {
        Bands actual;
        analysis.process(signal[slot], actual);
        const int newest = (slot + 1) * 64 - 1;
        for (int k = 0; k < 64; ++k) {
            std::complex<double> expected{};
            for (int tap = 0; tap <= std::min(639, newest); ++tap) {
                const int sample = newest - tap;
                expected += signal[sample / 64][sample % 64] * prot64[tap] * m[k][tap % 128];
            }
            const double error = std::abs(expected - actual[k]);
            require(error < 2e-12, "analysis differs from FIR and dense matrix");
            worst = std::max(worst, error);
        }
    }
}

void compare_synthesis(const std::vector<Bands>& input, double& worst) {
    static const auto n = matrix(-127.5L, 1.0L / 64);
    auto window = prot64;
    ooa::QmfSynthesis synthesis(window);
    window.fill(0);
    for (int slot = 0; slot < static_cast<int>(input.size()); ++slot) {
        Pcm actual;
        synthesis.process(input[slot], actual);
        for (int sample = 0; sample < 64; ++sample) {
            double expected = 0;
            // A past slot supplies the lower/upper modulation vector half at
            // even/odd window blocks. This reference directly addresses input time.
            for (int age = 0; age <= std::min(slot, 9); ++age) {
                const int j = sample + 64 * (age % 2);
                for (int k = 0; k < 64; ++k) {
                    expected += (input[slot-age][k] * n[k][j]).real() * prot64[64 * age + sample];
                }
            }
            const double error = std::abs(expected - actual[sample]);
            require(error < 3e-13, "synthesis differs from dense matrix and overlap-add");
            worst = std::max(worst, error);
        }
    }
}

void compare_banks() {
    double analysis_error = 0;
    double synthesis_error = 0;
    std::vector<Pcm> signal(25);
    signal[0][0] = 1;
    signal[3][63] = -1;
    compare_analysis(signal, analysis_error);
    std::uint32_t state = 0x91f4;
    for (auto& block : signal)
        for (auto& x : block) x = noise(state);
    compare_analysis(signal, analysis_error);
    for (std::size_t slot = 0; slot < signal.size(); ++slot)
        for (int j = 0; j < 64; ++j)
            signal[slot][j] = std::sin(0.137 * static_cast<double>(slot * 64 + j));
    compare_analysis(signal, analysis_error);

    for (int band : {0, 1, 31, 32, 63}) {
        std::vector<Bands> input(14);
        input[0][band] = {0, 1};
        input[3][band] = {1, -0.25};
        compare_synthesis(input, synthesis_error);
    }
    std::vector<Bands> input(25);
    for (auto& block : input)
        for (auto& x : block) x = {noise(state), noise(state)};
    compare_synthesis(input, synthesis_error);
    std::cout << "direct matrix max absolute error, analysis " << analysis_error
              << ", synthesis " << synthesis_error << '\n';
}

void impulse_response() {
    ooa::QmfAnalysis analysis(prot64);
    ooa::QmfSynthesis synthesis(prot64);
    double min_gain = 2, max_gain = 0, worst_spur = 0;
    for (int phase = 0; phase < 64; ++phase) {
        analysis.reset();
        synthesis.reset();
        for (int slot = 0; slot < 20; ++slot) {
            Pcm input{}, output;
            Bands bands;
            if (slot == 0) input[phase] = 1;
            analysis.process(input, bands);
            synthesis.process(bands, output);
            if (slot >= 10) require(bands == Bands{}, "analysis tail exceeds nine hops");
            if (slot >= 19) require(output == Pcm{}, "cascade tail exceeds eighteen hops");
            for (int j = 0; j < 64; ++j) {
                if (slot * 64 + j == 577 + phase) {
                    require(std::abs(output[j] - 1) < 1e-6, "delayed impulse gain");
                    min_gain = std::min(output[j], min_gain);
                    max_gain = std::max(output[j], max_gain);
                } else {
                    require(std::abs(output[j]) < 2.3e-4, "impulse leakage");
                    worst_spur = std::max(std::abs(output[j]), worst_spur);
                }
            }
        }
    }
    std::cout << "64 impulse phases, delay 577, gain [" << min_gain << ", "
              << max_gain << "], maximum sidelobe " << worst_spur << '\n';
}

void stream_and_reset() {
    std::uint32_t state = 0x1203;
    std::vector<Pcm> input(79);
    for (auto& block : input)
        for (double& x : block) x = noise(state);
    ooa::QmfAnalysis analysis(prot64);
    ooa::QmfSynthesis synthesis(prot64);
    std::vector<Pcm> first(input.size());
    std::vector<Bands> spectral(input.size());
    for (std::size_t t = 0; t < input.size(); ++t) {
        analysis.process(input[t], spectral[t]);
        synthesis.process(spectral[t], first[t]);
    }
    analysis.reset();
    synthesis.reset();
    std::size_t t = 0;
    double error_power = 0, signal_power = 0;
    for (auto chunk : {1, 13, 24, 2, 39}) {
        for (int hop = 0; hop < chunk; ++hop, ++t) {
            Bands bands;
            Pcm pcm;
            analysis.process(input[t], bands);
            synthesis.process(bands, pcm);
            require(bands == spectral[t] && pcm == first[t], "reset replay differs");
            for (std::size_t j = 0; j < 64; ++j) {
                const auto sample = t * 64 + j;
                if (sample < 577) continue;
                const auto delayed = sample - 577;
                const double expected = input[delayed / 64][delayed % 64];
                const double residual = pcm[j] - expected;
                signal_power += expected * expected;
                error_power += residual * residual;
            }
        }
    }
    const double snr = 10 * std::log10(signal_power / error_power);
    require(snr > 70, "identity cascade broadband SNR");
    std::cout << "broadband identity cascade SNR " << snr << " dB\n";
}

} // namespace

int main() {
    std::cout << std::setprecision(12);
    compare_banks();
    impulse_response();
    stream_and_reset();
}
