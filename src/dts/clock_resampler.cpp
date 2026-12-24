// SPDX-License-Identifier: Apache-2.0
#include "clock_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string_view>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;

// 44.1 and 48 kHz frames on the common 7,056 kHz clock.
constexpr std::int64_t tick_441 = 160, tick_48 = 147;
constexpr std::int64_t common_clock = 44100 * tick_441;
// The support spans 72 frames at 44.1 kHz on each side, as the narrow
// filters of the 44.1 kHz family. The pass band ends at 20 kHz and the
// stop band starts at the 44.1 kHz Nyquist frequency.
constexpr std::int64_t half_width = 72 * tick_441;
constexpr double cutoff_hz = 21025.0, beta = 10.5;

double bessel_i0(double x) {
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 100 && term > 1e-18 * sum; ++k) {
        const double t = x / (2.0 * k);
        term *= t * t;
        sum += term;
    }
    return sum;
}

// Floor and ceiling of a / b for b > 0 and any sign of a.
std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept { return a >= 0 ? a / b : -((-a + b - 1) / b); }
std::int64_t ceil_div(std::int64_t a, std::int64_t b) noexcept { return -floor_div(-a, b); }
} // namespace

// One kernel per output phase. Output n lies (B n) mod A ticks after
// input q = floor(B n / A) and reads inputs q + first .. q + first + size - 1.
struct ClockResampler::Bank {
    std::int64_t input_ticks, output_ticks;
    std::vector<std::int64_t> first;
    std::vector<std::vector<double>> kernels;

    Bank(std::int64_t input, std::int64_t output)
        : input_ticks(input), output_ticks(output), first(input), kernels(input) {
        const auto i0 = bessel_i0(beta);
        const auto tap = [&](std::int64_t k) {
            const double x = 2 * cutoff_hz * static_cast<double>(k) / common_clock;
            const double sinc = k ? std::sin(std::numbers::pi * x) / (std::numbers::pi * x) : 1.0;
            const double r = static_cast<double>(k) / half_width;
            return sinc * bessel_i0(beta * std::sqrt(std::max(0.0, 1 - r * r))) / i0;
        };
        for (std::int64_t phase = 0; phase < input; ++phase) {
            const auto low = ceil_div(phase - half_width, input), high = floor_div(phase + half_width, input);
            first[phase] = low;
            auto& kernel = kernels[phase];
            double sum = 0;
            for (auto o = low; o <= high; ++o) sum += kernel.emplace_back(tap(phase - input * o));
            // Unit DC gain for every phase, as for the power-of-two filters.
            for (auto& value : kernel) value /= sum;
        }
    }
};

bool ClockResampler::supported(unsigned input_rate, unsigned output_rate) noexcept {
    return (input_rate == 44100 && output_rate == 48000) || (input_rate == 48000 && output_rate == 44100);
}

ClockResampler::ClockResampler(unsigned input_rate, unsigned output_rate, unsigned channels,
                               std::uint64_t first_output)
    : channels_(channels), produced_(first_output) {
    if (!supported(input_rate, output_rate) || !channels) throw "unsupported_dts_external_mix_clock"sv;
    if (input_rate == 44100) {
        static const Bank up{tick_441, tick_48};
        bank_ = &up;
    } else {
        static const Bank down{tick_48, tick_441};
        bank_ = &down;
    }
    const auto start = ceil_div(bank_->output_ticks * static_cast<std::int64_t>(first_output) - half_width,
                                bank_->input_ticks);
    first_input_ = base_ = pushed_ = static_cast<std::uint64_t>(std::max<std::int64_t>(0, start));
}

unsigned ClockResampler::lookahead() const noexcept {
    return static_cast<unsigned>(floor_div(bank_->input_ticks - 1 + half_width, bank_->input_ticks));
}

unsigned ClockResampler::output_lookahead() const noexcept {
    return static_cast<unsigned>(ceil_div(half_width, bank_->output_ticks));
}

std::uint64_t ClockResampler::output_length(std::uint64_t input_frames, unsigned input_rate,
                                            unsigned output_rate) noexcept {
    // Output n belongs to the stream when n / output_rate < N / input_rate.
    return (input_frames * output_rate + input_rate - 1) / input_rate;
}

void ClockResampler::push(std::span<const float> interleaved) {
    if (ended_ || interleaved.size() % channels_) throw "unsupported_dts_external_mix_input"sv;
    input_.insert(input_.end(), interleaved.begin(), interleaved.end());
    pushed_ += interleaved.size() / channels_;
}

std::uint64_t ClockResampler::available() const noexcept {
    const auto a = bank_->input_ticks, b = bank_->output_ticks;
    const auto pushed = static_cast<std::int64_t>(pushed_);
    // Output n reads input floor((B n + W) / A) at most.
    const auto limit = ended_ ? ceil_div(a * pushed, b) : std::max<std::int64_t>(0, ceil_div(a * pushed - half_width, b));
    const auto done = static_cast<std::int64_t>(produced_);
    return limit > done ? static_cast<std::uint64_t>(limit - done) : 0;
}

std::vector<float> ClockResampler::read(unsigned frames) {
    if (frames > available()) throw "unsupported_dts_external_mix_lookahead"sv;
    const auto& bank = *bank_;
    const auto a = bank.input_ticks, b = bank.output_ticks;
    const auto base = static_cast<std::int64_t>(base_), pushed = static_cast<std::int64_t>(pushed_);
    std::vector<float> output(std::size_t{frames} * channels_);
    for (unsigned i = 0; i < frames; ++i) {
        const auto position = b * static_cast<std::int64_t>(produced_ + i);
        const auto q = position / a, phase = position - a * q;
        const auto& kernel = bank.kernels[phase];
        const auto first = q + bank.first[phase];
        // Zero before input 0 and after the end; first_input() covers the rest.
        const auto begin = std::max<std::int64_t>(0, std::max<std::int64_t>(base, 0) - first);
        const auto end = std::min<std::int64_t>(static_cast<std::int64_t>(kernel.size()), pushed - first);
        if (begin >= end) continue;
        const auto offset = static_cast<std::size_t>(first + begin - base) * channels_;
        for (unsigned c = 0; c < channels_; ++c) {
            double acc = 0;
            auto index = offset + c;
            for (auto k = begin; k < end; ++k, index += channels_) acc += input_[index] * kernel[k];
            output[std::size_t{i} * channels_ + c] = static_cast<float>(acc);
        }
    }
    produced_ += frames;
    const auto oldest = ceil_div(b * static_cast<std::int64_t>(produced_) - half_width, a);
    if (oldest > base + 4096) {
        const auto drop = std::min(oldest, pushed) - base;
        input_.erase(input_.begin(), input_.begin() + static_cast<std::ptrdiff_t>(drop * channels_));
        base_ += static_cast<std::uint64_t>(drop);
    }
    return output;
}

} // namespace ooa::dts
