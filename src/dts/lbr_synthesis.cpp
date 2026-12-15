// SPDX-License-Identifier: Apache-2.0
#include "lbr_synthesis.hpp"

#include <cmath>
#include <numbers>
#include <string_view>

namespace ooa::dts::lbr {
namespace {
using std::numbers::pi;

// TS 102 114 Tables 9-34 and 9-51. The squared windows are the quintic
// 10u^3 - 15u^4 + 6u^5 at sine-squared half-sample positions. The same
// polynomial gives complementary halves for all frame lengths.
double window(unsigned t, unsigned half) {
    const double s = std::sin(pi * (t + 0.5) / (2 * half));
    const double u = s * s;
    return std::sqrt(u * u * u * (10 + u * (6 * u - 15)));
}

const auto short_mdct = [] {
    std::array<std::array<double, 4>, 8> matrix{};
    for (unsigned t = 0; t < 8; ++t)
        for (unsigned k = 0; k < 4; ++k)
            matrix[t][k] = window(t, 4) * std::cos(pi / 4 * (t + 2.5) * (k + 0.5));
    return matrix;
}();

// §9.6.4. Isolated subband impulses locate the first affected edge at
// bands 12/13. The upper line subtracts both terms: the measured leakage
// ratios are -a/(1-a) upwards and +a/(1-a) downwards.
void cancel_alias(double& low, double& high, double a) {
    const double x = low * a, y = high * a;
    low += y - x;
    high -= x + y;
}

template<unsigned N>
struct Filterbank {
    std::array<double, N> weights;
    std::array<std::array<double, N>, N> cosine;

    Filterbank() {
        for (unsigned i = 0; i < N; ++i) {
            weights[i] = window(i, N);
            for (unsigned j = 0; j < N; ++j)
                cosine[i][j] = std::cos(pi / N * (i + 0.5) * (j + 0.5)) * 0x1p-25;
        }
    }

    void process(std::span<const float> tones, std::span<const float> residual,
                 std::span<float> pcm, std::span<std::array<float, 4>> history,
                 std::span<double> overlap, unsigned lines) const {
        // The coded low bands occupy the same frequencies on the output
        // clock. Only the long inverse transform and its window grow.
        const double residual_gain = 4 / std::sqrt(double(lines));
        for (unsigned step = 0; step < 32; ++step) {
            std::array<double, N> spectrum{};
            for (unsigned b = 0; b < lines / 4; ++b) {
                for (unsigned t = 0; t < 4; ++t) {
                    const float next = residual.empty() ? 0 : residual[b * 128 + step * 4 + t];
                    for (unsigned k = 0; k < 4; ++k)
                        spectrum[4 * b + k] += short_mdct[t][k] * history[b][t] +
                                               short_mdct[t + 4][k] * next;
                    history[b][t] = next;
                }
            }
            for (unsigned edge = 13 * 4; edge < lines; edge += 4) {
                cancel_alias(spectrum[edge - 1], spectrum[edge], 0.30865828381746);
                cancel_alias(spectrum[edge - 2], spectrum[edge + 1], 0.03806023374436);
            }

            // Combine WavSyn after residual alias cancellation. The unscaled
            // DCT-IV includes the 2^-25 gain for normalized float PCM.
            std::array<double, N> dct{};
            for (unsigned k = 0; k < lines; ++k) {
                const double value = spectrum[k] * residual_gain +
                                     (tones.empty() ? 0 : tones[step * lines + k]);
                for (unsigned t = 0; t < N; ++t)
                    dct[t] += value * cosine[k][t];
            }

            // IMDCT: antisymmetric first half and symmetric second half.
            // Store one value per mirrored pair across steps and AU boundaries.
            for (unsigned i = 0; i < N / 2; ++i) {
                const auto j = N - 1 - i;
                const double head = dct[N / 2 + i];
                pcm[step * N + i] = static_cast<float>(weights[i] * head + weights[j] * overlap[i]);
                pcm[step * N + j] = static_cast<float>(weights[i] * overlap[i] - weights[j] * head);
                overlap[i] = -dct[N / 2 - 1 - i];
            }
        }
    }
};

// Initialize only the transform used by the selected stream. Decoding
// takes place on the host worker thread.
template<unsigned N>
const Filterbank<N>& bank() {
    static const Filterbank<N> instance;
    return instance;
}
} // namespace

void Synthesis::process(std::span<const float> tones, std::span<const float> residual,
                        std::span<float> pcm) {
    const auto coded = !tones.empty() ? tones.size() : !residual.empty() ? residual.size() : pcm.size();
    if (coded > pcm.size() || coded % 128 || coded > history_.size() * 128 ||
        (!residual.empty() && residual.size() != coded))
        throw std::string_view("unsupported_dts_lbr_synthesis_shape");
    const auto lines = static_cast<unsigned>(coded / 32);
    switch (pcm.size()) {
        case 1024: return bank<32>().process(tones, residual, pcm, history_, overlap_, lines);
        case 1536: return bank<48>().process(tones, residual, pcm, history_, overlap_, lines);
        case 2048: return bank<64>().process(tones, residual, pcm, history_, overlap_, lines);
        case 3072: return bank<96>().process(tones, residual, pcm, history_, overlap_, lines);
        case 4096: return bank<128>().process(tones, residual, pcm, history_, overlap_, lines);
        case 6144: return bank<192>().process(tones, residual, pcm, history_, overlap_, lines);
        default: throw std::string_view("unsupported_dts_lbr_frame_length");
    }
}

} // namespace ooa::dts::lbr
