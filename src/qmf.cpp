// SPDX-License-Identifier: Apache-2.0
#include "ooa/qmf.hpp"

#include <kiss_fft.h>

#include <algorithm>
#include <numbers>
#include <type_traits>

namespace ooa {
namespace {

static_assert(std::is_same_v<kiss_fft_scalar, double>);
constexpr std::size_t n = 64;

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};

struct Modulation {
    explicit Modulation(std::span<const float, 640> prototype)
        : plan(kiss_fft_alloc(2 * n, 1, nullptr, nullptr)) {
        if (!plan) throw std::bad_alloc();
        std::copy(prototype.begin(), prototype.end(), window.begin());
        constexpr double step = std::numbers::pi / (2 * n);
        for (std::size_t j = 0; j < sample_rotation.size(); ++j)
            sample_rotation[j] = std::polar(1.0, step * static_cast<double>(j));
        for (std::size_t k = 0; k < n; ++k)
            band_rotation[k] = std::polar(1.0, -step * (static_cast<double>(k) + 0.5));
    }

    void transform() noexcept { kiss_fft(plan.get(), input.data(), output.data()); }

    std::unique_ptr<kiss_fft_state, FreePlan> plan;
    std::array<double, 640> window;
    std::array<std::complex<double>, 2 * n> sample_rotation;
    std::array<std::complex<double>, n> band_rotation;
    std::array<kiss_fft_cpx, 2 * n> input{};
    std::array<kiss_fft_cpx, 2 * n> output;
};

std::complex<double> as_complex(kiss_fft_cpx sample) noexcept {
    return {sample.r, sample.i};
}

} // namespace

struct QmfAnalysis::State {
    Modulation modulation;
    std::array<double, 640> history{};
};

QmfAnalysis::QmfAnalysis(std::span<const float, 640> window)
    : state_(new State{Modulation(window)}) {}
QmfAnalysis::~QmfAnalysis() = default;
QmfAnalysis::QmfAnalysis(QmfAnalysis&&) noexcept = default;
QmfAnalysis& QmfAnalysis::operator=(QmfAnalysis&&) noexcept = default;

void QmfAnalysis::reset() noexcept { state_->history.fill(0.0); }

void QmfAnalysis::process(std::span<const double, n> pcm,
                          std::array<std::complex<double>, n>& bands) noexcept {
    auto& [mod, history] = *state_;
    std::copy_backward(history.begin(), history.end() - n, history.end());
    std::reverse_copy(pcm.begin(), pcm.end(), history.begin());

    // §7.2 M: rotate the 128 polyphase sums, apply the unscaled positive-sign
    // DFT, then compensate the half-sample origin at each band.
    for (std::size_t j = 0; j < 2 * n; ++j) {
        double sum = 0.0;
        for (std::size_t tap = j; tap < history.size(); tap += 2 * n)
            sum += history[tap] * mod.window[tap];
        auto value = sum * mod.sample_rotation[j];
        mod.input[j] = {value.real(), value.imag()};
    }
    mod.transform();
    for (std::size_t k = 0; k < n; ++k)
        bands[k] = as_complex(mod.output[k]) * mod.band_rotation[k];
}

struct QmfSynthesis::State {
    Modulation modulation;
    std::array<double, 1280> history{};
};

QmfSynthesis::QmfSynthesis(std::span<const float, 640> window)
    : state_(new State{Modulation(window)}) {}
QmfSynthesis::~QmfSynthesis() = default;
QmfSynthesis::QmfSynthesis(QmfSynthesis&&) noexcept = default;
QmfSynthesis& QmfSynthesis::operator=(QmfSynthesis&&) noexcept = default;

void QmfSynthesis::reset() noexcept { state_->history.fill(0.0); }

void QmfSynthesis::process(const std::array<std::complex<double>, n>& bands,
                           std::span<double, n> pcm) noexcept {
    auto& [mod, history] = *state_;
    std::copy_backward(history.begin(), history.end() - 2 * n, history.end());

    // §7.3 printed matrix N uses j - 2n + 1/2. The -2n shift contributes
    // exp(-i*2*pi*(k+1/2)) = -1. FFT input bins n..2n-1 stay zero.
    for (std::size_t k = 0; k < n; ++k) {
        auto value = bands[k] * std::conj(mod.band_rotation[k]) * (-1.0 / n);
        mod.input[k] = {value.real(), value.imag()};
    }
    mod.transform();
    for (std::size_t j = 0; j < 2 * n; ++j)
        history[j] = (as_complex(mod.output[j]) * mod.sample_rotation[j]).real();

    for (std::size_t j = 0; j < n; ++j) {
        double sum = 0.0;
        for (std::size_t block = 0; block < 5; ++block) {
            const auto tap = 2 * n * block + j;
            const auto offset = 4 * n * block + j;
            sum += mod.window[tap] * history[offset];
            sum += mod.window[tap + n] * history[offset + 3 * n];
        }
        pcm[j] = sum;
    }
}

} // namespace ooa
