// SPDX-License-Identifier: Apache-2.0
#include "ace_stream.hpp"

#include <kiss_fft.h>

#include <algorithm>
#include <complex>
#include <memory>
#include <numbers>
#include <type_traits>

namespace ooa::dts::ace {

// TS 103 491 §9.10.5.4. Two successive sequency-ordered transforms
// cancel on the shared frequency bits. Joining a pair of time slots
// leaves a two-point butterfly with the second sign flipped on odd
// absolute bins. Splitting uses the transpose of that butterfly.
void reshape(std::span<float> band, unsigned start, unsigned old_blocks, unsigned new_blocks) {
    if (old_blocks == new_blocks) return;
    constexpr float scale = std::numbers::sqrt2_v<float> * .5f;
    Plane scratch;
    auto input = band, output = std::span(scratch).first(band.size());
    const bool join = old_blocks > new_blocks;
    while (old_blocks != new_blocks) {
        const unsigned more = join ? old_blocks : 2 * old_blocks;
        const auto width = band.size() / more;
        const unsigned first = start / more;
        for (std::size_t base = 0; base < band.size(); base += 2 * width) {
            for (std::size_t i = 0; i < width; ++i) {
                const float sign = ((first + i) & 1) ? -1.f : 1.f;
                if (join) {
                    const auto a = input[base + i], b = input[base + width + i] * sign;
                    output[base + 2 * i] = scale * (a + b);
                    output[base + 2 * i + 1] = scale * (a - b);
                } else {
                    const auto a = input[base + 2 * i], b = input[base + 2 * i + 1];
                    output[base + i] = scale * (a + b);
                    output[base + width + i] = scale * (a - b) * sign;
                }
            }
        }
        std::swap(input, output);
        old_blocks = join ? more / 2 : more;
    }
    if (input.data() != band.data()) std::ranges::copy(input, band.begin());
}

namespace {
using std::numbers::pi;
constexpr unsigned frame_size = 1024;
constexpr unsigned short_size = frame_size / 8;
static_assert(std::is_same_v<kiss_fft_scalar, double>);

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};

// The central N samples of the IMDCT are the negated DCT-IV in reverse
// time order. Reversing bins as printed in Table 9-114 would interchange
// DC and Nyquist. Pair 2j with N-1-2j for one N/2-point complex FFT.
template<unsigned N>
struct Inverse {
    std::unique_ptr<kiss_fft_state, FreePlan> plan{kiss_fft_alloc(N / 2, 0, nullptr, nullptr)};
    std::array<std::complex<double>, N / 2> phase;
    std::array<double, N / 2> rise, fall;

    Inverse() {
        if (!plan) throw std::bad_alloc();
        for (unsigned i = 0; i < N / 2; ++i) {
            phase[i] = std::polar(1., -pi * (i + .125) / N);
            const auto s = std::sin(.5 * pi * (i + .5) / N);
            rise[i] = std::sin(.5 * pi * s * s);
            fall[i] = std::cos(.5 * pi * s * s);
        }
    }

    void transform(float* data) const {
        std::array<kiss_fft_cpx, N / 2> input, output;
        for (unsigned i = 0; i < N / 2; ++i) {
            const auto z = phase[i] * std::complex<double>{data[2 * i], data[N - 1 - 2 * i]};
            input[i] = {z.real(), z.imag()};
        }
        kiss_fft(plan.get(), input.data(), output.data());
        const double scale = std::sqrt(2. / N);
        for (unsigned i = 0; i < N / 2; ++i) {
            const auto z = phase[i] * std::complex<double>{output[i].r, output[i].i};
            data[N - 1 - 2 * i] = static_cast<float>(-scale * z.real());
            data[2 * i] = static_cast<float>(scale * z.imag());
        }
    }

    // At a long/short boundary K=min(N_prev,N_curr). Only these K
    // samples participate. The outer plateaus are the identity rotation.
    void overlap(float* left_end, float* right) const {
        auto* left = left_end - N / 2;
        for (unsigned i = 0; i < N / 2; ++i) {
            const auto j = N / 2 - 1 - i;
            const auto a = left[i], b = right[j];
            left[i] = static_cast<float>(fall[i] * a - rise[i] * b);
            right[j] = static_cast<float>(rise[i] * a + fall[i] * b);
        }
    }
};

// §9.10.7. Work within one band's eight consecutive time slices. Noise
// draws belong to the stream, so a cloned decoder resumes the same series.
void fill_holes(Stream& stream, unsigned channel, unsigned band, std::span<float> values) {
    const auto level = stream.lognorm[channel][band];
    if (level == -32) return;
    const auto norm = static_cast<float>(std::exp2(level));
    const auto width = values.size() / 8;
    const auto bits = stream.alloc[band] / static_cast<double>(values.size() * stream.active);
    const auto amplitude = static_cast<float>(norm * std::exp2(-2 * bits) / std::sqrt(values.size()));
    bool filled = false;
    for (unsigned i = 0; i < 8; ++i) {
        const auto slice = values.subspan(i * width, width);
        if (std::ranges::any_of(slice, [](float v) { return v != 0; })) continue;
        for (auto& sample : slice) sample = stream.random() < .5f ? -amplitude : amplitude;
        filled = true;
    }
    if (filled) normalize(values, norm);
}

void inverse(Stream& stream, unsigned channel, Plane& previous, bool was_short) {
    static const Inverse<short_size> small;
    static const Inverse<frame_size> large;
    auto& current = stream.spectra[channel];
    auto* tail = previous.data() + frame_size;
    if (!stream.short_frame) {
        large.transform(current.data());
        if (was_short) small.overlap(tail, current.data());
        else large.overlap(tail, current.data());
        return;
    }

    const auto& config = tables::bands(stream.rate);
    Plane blocks{};
    for (unsigned b = 0; b < stream.effective_bands; ++b) {
        const auto band = std::span(current).subspan(config.boundary[b], config.size[b]);
        if (stream.thf && channel >= stream.first && channel < stream.first + stream.active)
            fill_holes(stream, channel, b, band);
        const auto width = band.size() / 8;
        for (unsigned i = 0; i < 8; ++i)
            std::copy_n(band.data() + i * width, width,
                        blocks.data() + i * short_size + config.boundary[b] / 8);
    }
    for (unsigned i = 0; i < frame_size; i += short_size) {
        auto* block = blocks.data() + i;
        small.transform(block);
        small.overlap(i ? block : tail, block);
    }
    current = blocks;
}

// §9.10.6. The predictor reads five already reconstructed samples around
// t-lag (3 <= lag <= 1022). The ring holds the signal before de-emphasis.
float predict(const Plane& history, unsigned t, unsigned lag, const std::array<float, 3>& coefficients) {
    if (!lag) return 0;
    const auto i = t + frame_size - lag;
    const auto at = [&](unsigned n) { return history[n % frame_size]; };
    return coefficients[0] * at(i) + coefficients[1] * (at(i - 1) + at(i + 1)) +
           coefficients[2] * (at(i - 2) + at(i + 2));
}

void restore(Synthesis& state, unsigned channel, Plane& output) {
    auto& history = state.history[channel];
    const auto& pcm = state.pending[channel];
    if (state.lag || state.old_lag) {
        constexpr unsigned transition = 102;
        const auto diff = std::abs(state.coefficients[0] - state.old_coefficients[0]);
        const auto alpha = state.lag != state.old_lag ? 2. : diff < .25f ? 1.75 : diff < .5f ? 2. : 2.5;
        for (unsigned n = 0; n < frame_size; ++n) {
            float prediction = predict(history, n, state.lag, state.coefficients);
            if (n < transition) {
                const auto weight = std::pow(std::sin(pi * .5 * (n + .5) / transition), alpha);
                const auto before = predict(history, n, state.old_lag, state.old_coefficients);
                prediction = static_cast<float>(std::lerp(before, prediction, weight));
            }
            history[n] = pcm[n] + prediction;
        }
    } else {
        history = pcm;
    }
    auto& memory = state.feedback[channel];
    if (state.deemphasis) {
        for (unsigned n = 0; n < frame_size; ++n) {
            output[n] = history[n] + memory;
            memory = .85f * output[n];
        }
    } else {
        memory = 0;
        output = history;
    }
}
} // namespace

bool synthesize(Stream& stream, Synthesis& state, std::span<Plane> out) {
    const bool ready = state.primed;
    for (unsigned ch = 0; ch < stream.channels; ++ch) {
        inverse(stream, ch, state.pending[ch], state.short_frame);
        if (ready) restore(state, ch, out[ch]);
        state.pending[ch] = stream.spectra[ch];
    }
    state.old_lag = state.lag;
    state.old_coefficients = state.coefficients;
    state.lag = stream.lag;
    state.coefficients = stream.coefficients;
    state.short_frame = stream.short_frame;
    state.deemphasis = stream.deemphasis;
    state.primed = true;
    return ready;
}

} // namespace ooa::dts::ace
