// SPDX-License-Identifier: Apache-2.0
#include "synthesis.hpp"

#include <kiss_fft.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace ooa::ac4 {
namespace {
using std::numbers::pi;
static_assert(std::is_same_v<kiss_fft_scalar, double>);

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};

// §5.5.3 Table 186. Fixed-size blocks at the base sampling frequency.
double window_alpha(std::size_t n) {
    switch (n) {
    case 2048: case 1920: case 1536: return 3.;
    case 1024: case 960: case 768: return 4.;
    case 512: case 384: return 4.5;
    default: throw std::invalid_argument("Unsupported AC-4 full block length");
    }
}

// I0(pi*alpha) cancels in the cumulative ratio. Each term of I0(x)
// follows from the last by (x/2)^2 / k^2.
void make_window(std::span<double> rise, double alpha) {
    const double n = static_cast<double>(rise.size());
    double total = 0;
    for (std::size_t i = 0; i < rise.size(); ++i) {
        const double t = static_cast<double>(i) / n;
        const double quarter_x2 = alpha * alpha * pi * pi * t * (1 - t);
        double kernel = 1, term = 1;
        for (unsigned k = 1; term > std::numeric_limits<double>::epsilon() * kernel; ++k) {
            term *= quarter_x2 / (k * k);
            kernel += term;
        }
        total += kernel;
        rise[i] = total;
    }
    total += 1; // The denominator includes kernel[N] = I0(0).
    for (auto& v : rise) v = std::sqrt(v / total);
}
} // namespace

struct Synthesis::State {
    std::unique_ptr<kiss_fft_state, FreePlan> plan;
    std::vector<std::complex<double>> phase;
    std::vector<kiss_fft_cpx> input, output;
    std::vector<double> rise, overlap;

    State(std::size_t n, double alpha)
        : plan(kiss_fft_alloc(static_cast<int>(n / 2), 1, nullptr, nullptr)),
          phase(n / 2), input(n / 2), output(n / 2), rise(n), overlap(n) {
        if (!plan) throw std::bad_alloc();
        for (std::size_t i = 0; i < phase.size(); ++i)
            phase[i] = std::polar(1., pi * (static_cast<double>(i) + .125) / static_cast<double>(n));
        make_window(rise, alpha);
    }
};

Synthesis::Synthesis(std::size_t frame_length)
    : state_(std::make_unique<State>(frame_length, window_alpha(frame_length))) {}
Synthesis::~Synthesis() = default;
Synthesis::Synthesis(Synthesis&&) noexcept = default;
Synthesis& Synthesis::operator=(Synthesis&&) noexcept = default;

void Synthesis::reset() noexcept { std::ranges::fill(state_->overlap, 0.); }

bool Synthesis::process(std::span<const double> spectrum, std::span<float> pcm) noexcept {
    auto& [plan, phase, input, y, rise, overlap] = *state_;
    const auto n = overlap.size();
    if (spectrum.size() != n || pcm.size() != n) return false;

    // §5.5.2.2 steps 1–4. The negatives on the two rotations cancel.
    // KISS FFT's inverse is unscaled, so the post-rotation carries 1/N.
    for (std::size_t k = 0; k < n / 2; ++k) {
        const auto z = phase[k] * std::complex<double>{spectrum[n - 1 - 2 * k], spectrum[2 * k]};
        input[k] = {z.real(), z.imag()};
    }
    kiss_fft(plan.get(), input.data(), y.data());
    const double scale = 1. / static_cast<double>(n);
    for (std::size_t k = 0; k < n / 2; ++k) {
        const auto z = phase[k] * std::complex<double>{y[k].r, y[k].i} * scale;
        y[k] = {z.real(), z.imag()};
    }

    // Steps 5–6 with Nprev = N = Nfull. The falling window is the
    // reversed rise. Keep the new right half unwindowed for the next call.
    const auto emit = [&](std::size_t i, double left, double right) {
        pcm[i] = static_cast<float>(rise[i] * left + rise[n - 1 - i] * overlap[i]);
        overlap[i] = right;
    };
    const auto q = n / 4;
    for (std::size_t i = 0; i < q; ++i) {
        emit(2 * i, y[q + i].i, y[q + i].r);
        emit(2 * i + 1, -y[q - 1 - i].r, -y[q - 1 - i].i);
        emit(n / 2 + 2 * i, y[i].r, -y[i].i);
        emit(n / 2 + 2 * i + 1, -y[n / 2 - 1 - i].i, y[n / 2 - 1 - i].r);
    }
    return true;
}

} // namespace ooa::ac4
