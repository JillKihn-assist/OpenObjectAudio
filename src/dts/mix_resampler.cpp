// SPDX-License-Identifier: Apache-2.0
#include "mix_resampler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string_view>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;

double bessel_i0(double x) {
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 100 && term > 1e-18 * sum; ++k) {
        const double t = x / (2.0 * k);
        term *= t * t;
        sum += term;
    }
    return sum;
}
} // namespace

// Centre the Kaiser-windowed sinc transition between 20 kHz and the
// lower Nyquist frequency. The shorter 2.05 kHz transition at 44.1 kHz
// needs more taps than the 4 kHz transition at 48 kHz.
struct MixResampler::Taps {
    int half;
    std::vector<double> full;
    std::array<std::vector<double>, 2> phases;

    Taps(int radius, double cutoff, double beta) : half(radius), full(2 * half + 1) {
        double sum = 0;
        for (int k = -half; k <= half; ++k) {
            const double x = 2 * cutoff * k;
            const double sinc = k ? std::sin(std::numbers::pi * x) / (std::numbers::pi * x) : 1.0;
            const double r = static_cast<double>(k) / half;
            const double window = bessel_i0(beta * std::sqrt(1 - r * r)) / bessel_i0(beta);
            sum += full[k + half] = 2 * cutoff * sinc * window;
        }
        for (auto& tap : full) tap /= sum;
        // Output 2m + p reads input m + o with weight h[p - 2o].
        // Normalise each interpolation phase to unit DC gain.
        for (int p = 0; p < 2; ++p) {
            phases[p].resize(half + 1);
            double total = 0;
            for (int o = -half / 2; o <= half / 2; ++o) {
                const int j = p - 2 * o;
                if (j < -half || j > half) continue;
                total += phases[p][o + half / 2] = full[j + half];
            }
            for (auto& tap : phases[p]) tap /= total;
        }
    }
};

bool MixResampler::supported(unsigned input_rate, unsigned output_rate) noexcept {
    const auto [low, high] = std::minmax(input_rate, output_rate);
    return (low == 44100 || low == 48000) && high == 2 * low;
}

MixResampler::MixResampler(unsigned input_rate, unsigned output_rate, unsigned channels)
    : channels_(channels), up_(input_rate < output_rate) {
    if (!supported(input_rate, output_rate) || !channels) throw "unsupported_dts_mix_clock"sv;
    if (std::min(input_rate, output_rate) == 44100) {
        static const Taps taps_44100{144, 21025.0 / 88200.0, 10.5};
        taps_ = &taps_44100;
    } else {
        static const Taps taps_48000{80, 22000.0 / 96000.0, 10.06};
        taps_ = &taps_48000;
    }
}

const std::vector<double>& MixResampler::prototype() const noexcept { return taps_->full; }

unsigned MixResampler::lookahead() const noexcept { return up_ ? taps_->half / 2 : taps_->half; }
unsigned MixResampler::output_lookahead() const noexcept { return up_ ? taps_->half : taps_->half / 2; }

void MixResampler::push(std::span<const float> interleaved) {
    if (ended_ || interleaved.size() % channels_) throw "unsupported_dts_mix_resampler_input"sv;
    input_.insert(input_.end(), interleaved.begin(), interleaved.end());
    pushed_ += interleaved.size() / channels_;
}

std::uint64_t MixResampler::available() const noexcept {
    const auto lead = lookahead();
    std::uint64_t limit = up_ ? 2 * pushed_ : pushed_ / 2;
    if (!ended_) {
        // Highest input read by output n: n / 2 + lead upward, 2n + lead downward.
        const std::uint64_t ready = pushed_ <= lead ? 0
                                    : up_ ? 2 * (pushed_ - lead)
                                          : (pushed_ - lead + 1) / 2;
        limit = std::min(limit, ready);
    }
    return limit > produced_ ? limit - produced_ : 0;
}

float MixResampler::sample(std::int64_t index, unsigned channel) const noexcept {
    if (index < 0 || static_cast<std::uint64_t>(index) >= pushed_) return 0.0f;
    return input_[(static_cast<std::uint64_t>(index) - base_) * channels_ + channel];
}

std::vector<float> MixResampler::read(unsigned frames) {
    if (frames > available()) throw "unsupported_dts_mix_resampler_lookahead"sv;
    const auto& t = *taps_;
    const int half = t.half;
    std::vector<float> output(std::size_t{frames} * channels_);
    for (unsigned i = 0; i < frames; ++i) {
        const auto n = static_cast<std::int64_t>(produced_ + i);
        for (unsigned c = 0; c < channels_; ++c) {
            double acc = 0;
            if (up_) {
                const auto& phase = t.phases[n & 1];
                const auto m = n >> 1;
                for (int o = -half / 2; o <= half / 2; ++o)
                    acc += sample(m + o, c) * phase[o + half / 2];
            } else {
                for (int k = -half; k <= half; ++k) acc += sample(2 * n + k, c) * t.full[k + half];
            }
            output[std::size_t{i} * channels_ + c] = static_cast<float>(acc);
        }
    }
    produced_ += frames;
    // Keep the history needed by the next output, dropping it in blocks.
    const auto next = static_cast<std::int64_t>(produced_);
    const auto oldest = up_ ? (next >> 1) - half / 2 : 2 * next - half;
    if (oldest > static_cast<std::int64_t>(base_) + 4096) {
        const auto drop = static_cast<std::uint64_t>(oldest) - base_;
        input_.erase(input_.begin(), input_.begin() + static_cast<std::ptrdiff_t>(drop * channels_));
        base_ += drop;
    }
    return output;
}

} // namespace ooa::dts
