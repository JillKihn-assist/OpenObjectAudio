// SPDX-License-Identifier: Apache-2.0
#include "eac3_imdct.hpp"
#include "eac3_window.hpp"

#include <kiss_fft.h>

#include <complex>
#include <memory>
#include <numbers>
#include <type_traits>

namespace ooa::eac3 {
namespace {

static_assert(std::is_same_v<kiss_fft_scalar, double>);

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};

// DCT-IV of N bins. Pair bin 2k with N-1-2k. The real and negative
// imaginary parts give output 2j and N-1-2j after rotation by
// -pi (2k + 1/2)(2j + 1/2) / N. The FFT supplies the 4kj term.
template<std::size_t N>
class DctIV {
public:
    DctIV() : fft_(kiss_fft_alloc(N / 2, 0, nullptr, nullptr)) {
        if (!fft_) throw std::bad_alloc();
        for (std::size_t k = 0; k < phase_.size(); ++k)
            phase_[k] = std::polar(1., -std::numbers::pi * (static_cast<double>(k) + .125) / N);
    }

    void run(std::span<const float, 256> spectrum, std::size_t offset, std::span<double, N> out) const noexcept {
        constexpr auto stride = 256 / N;
        std::array<kiss_fft_cpx, N / 2> input, transformed;
        for (std::size_t k = 0; k < phase_.size(); ++k) {
            const std::complex<double> pair{spectrum[offset + stride * (2 * k)],
                                            spectrum[offset + stride * (N - 1 - 2 * k)]};
            const auto z = pair * phase_[k];
            input[k] = {z.real(), z.imag()};
        }
        kiss_fft(fft_.get(), input.data(), transformed.data());
        for (std::size_t j = 0; j < phase_.size(); ++j) {
            const auto z = std::complex<double>{transformed[j].r, transformed[j].i} * phase_[j];
            out[2 * j] = z.real();
            out[N - 1 - 2 * j] = -z.imag();
        }
    }

private:
    std::unique_ptr<kiss_fft_state, FreePlan> fft_;
    std::array<std::complex<double>, N / 2> phase_;
};

} // namespace

struct Imdct::Plans {
    DctIV<256> full;
    DctIV<128> half;
    const std::array<double, 256>& window = kbd_window();
};

Imdct::Imdct() {
    static const Plans plans;
    plans_ = &plans;
}

void Imdct::process(std::span<const float, 256> coefficients, bool short_blocks,
                    std::span<float, 256> output) noexcept {
    // TS 102 366 §§6.9.4, 7.2.3.2. The three phase origins (128 for
    // long, 0 and 128 for short) yield the same two half-block symmetries.
    std::array<double, 256> folded;
    if (short_blocks) {
        plans_->half.run(coefficients, 0, std::span{folded}.last<128>());
        plans_->half.run(coefficients, 1, std::span{folded}.first<128>());
    } else {
        plans_->full.run(coefficients, 0, folded);
    }

    // The incoming half is antisymmetric and the previous tail symmetric.
    // A single unwindowed sample of each determines both points of a pair.
    const auto& window = plans_->window;
    for (std::size_t n = 0; n < 128; ++n) {
        const auto m = 255 - n;
        const auto head = folded[128 + n];
        output[n] = static_cast<float>(window[m] * tail_[n] - window[n] * head);
        output[m] = static_cast<float>(window[n] * tail_[n] + window[m] * head);
        tail_[n] = folded[127 - n];
    }
}

} // namespace ooa::eac3
