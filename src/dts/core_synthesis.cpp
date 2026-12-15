// SPDX-License-Identifier: Apache-2.0
#include "core_synthesis.hpp"

#include <ooa_dts_tables.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace ooa::dts {
namespace {
using Sample = std::int32_t;
using Wide = std::int64_t;
template<std::size_t N> using Block = std::array<Sample, N>;

Sample clip(Wide value) noexcept {
    return static_cast<Sample>(std::clamp<Wide>(value, -8388608, 8388607));
}

Sample rounded(Wide value, unsigned bits) noexcept {
    return static_cast<Sample>((value + (Wide{1} << (bits - 1))) >> bits);
}

template<std::size_t N>
constexpr Block<N> fir(const std::array<double, N>& coefficients, double gain) {
    Block<N> taps{};
    for (std::size_t i = 0; i < taps.size(); ++i) {
        const double scaled = coefficients[i] * gain;
        taps[i] = static_cast<Sample>(scaled + (scaled < 0 ? -0.5 : 0.5));
    }
    return taps;
}

// TS 102 114 C.3.6 and D.8. Fold the synthesis gain 128 sqrt(2) into
// Q21 FIR taps. The normalized square root has 23 fractional bits.
constexpr double core_gain = static_cast<float>(std::numbers::sqrt2) * (1 << 28);
constexpr auto nonperfect_fir = fir(tables::nonperfect, core_gain);
constexpr auto perfect_fir = [] {
    auto taps = fir(tables::perfect, core_gain);
    // Two antisymmetric pairs lose one Q21 unit at D.8's decimal precision.
    // Recovered by isolating each of the 32 bands with ABITS=2 impulses
    // at scale6 indices 43, 52, 56 and 60 against bit-exact Core PCM.
    taps[239] = -5820300;
    taps[248] = -6885168;
    taps[272] = -taps[239];
    taps[263] = -taps[248];
    return taps;
}();

// Reciprocals above unity retain 23 significant bits. Keep the resulting
// multipliers on the same Q23 grid as the cosine matrices.
template<std::size_t N>
Block<N> gains(double numerator) {
    Block<N> result{};
    for (unsigned i = 0; i < N; ++i) {
        const double value = numerator / std::cos((2 * i + 1) * std::numbers::pi / (4 * N));
        const auto unit = 1 << std::max(0, std::ilogb(value) + 1);
        result[i] = static_cast<Sample>(std::round(value * (1 << 23) / unit)) * unit;
    }
    return result;
}

using Matrix = std::array<Block<8>, 8>;

Matrix cosine_matrix(double offset) {
    Matrix matrix{};
    for (unsigned i = 0; i < 8; ++i)
        for (unsigned j = 0; j < 8; ++j) {
            const double phase = (i + 0.5) * (j + offset) * std::numbers::pi / 8;
            matrix[i][j] = static_cast<Sample>(std::round(std::cos(phase) * (1 << 23)));
        }
    return matrix;
}

const auto dct_iii = cosine_matrix(0);
const auto dct_iv = cosine_matrix(0.5);
template<std::size_t N> const auto reciprocal = gains<N>(0.5);
const auto gain32 = gains<32>(0.125);

#ifdef OOA_HAVE_DTS_X96
// TS 102 114 §6.2 and D.9. The prototype already includes the alternating
// 128-tap signs. Use a 512 gain in Q20 and a DCT-IV scaled by 1/(4 sqrt(2)).
constexpr auto x96_fir = fir(tables::x96, 1 << 29);
const auto gain64 = gains<64>(0.125 / std::numbers::sqrt2);
#endif

Block<8> transform(const Matrix& matrix, const Block<8>& input) noexcept {
    Block<8> output{};
    for (unsigned i = 0; i < 8; ++i) {
        Wide sum{};
        for (unsigned j = 0; j < 8; ++j)
            sum += Wide{matrix[i][j]} * input[j];
        output[i] = clip(rounded(sum, 23));
    }
    return output;
}

// A DCT-III separates even and odd bands. Sum adjacent odd inputs before
// the smaller DCT-III, then undo the cosine factor when combining halves.
template<std::size_t N>
Block<N> type_iii(const Block<N>& input) noexcept {
    if constexpr (N == 8) {
        return transform(dct_iii, input);
    } else {
        Block<N / 2> even{}, odd{};
        for (unsigned i = 0; i < N / 2; ++i) {
            even[i] = input[2 * i];
            odd[i] = clip(input[2 * i + 1] + (i ? input[2 * i - 1] : 0));
        }
        even = type_iii(even);
        odd = type_iii(odd);
        Block<N> result{};
        for (unsigned i = 0; i < N / 2; ++i) {
            const auto term = rounded(Wide{odd[i]} * reciprocal<N / 2>[i], 23);
            result[i] = clip(even[i] + term);
            result[N - 1 - i] = clip(even[i] - term);
        }
        return result;
    }
}

// C.3.6 splits a DCT-IV into half-size DCT-IV and DCT-III transforms.
// Keep the fixed-point rounding at each stage down to the 8-point kernels.
template<std::size_t N>
Block<N> type_iv(const Block<N>& input, const Block<N>& gain, int scale) noexcept {
    Block<N / 2> a{}, b{};
    for (unsigned i = 0; i < N / 2; ++i) {
        a[i] = clip(input[2 * i] + input[2 * i + 1]);
        b[i] = clip(input[2 * i] + (i ? input[2 * i - 1] : 0));
    }
    if constexpr (N == 16)
        a = transform(dct_iv, a);
    else
        a = type_iv(a, reciprocal<N / 2>, 1);
    b = type_iii(b);
    Block<N> result{};
    for (unsigned i = 0; i < N / 2; ++i) {
        const auto j = N - 1 - i;
        result[i] = clip(rounded(Wide{a[i] + b[i]} * gain[i], 23) * scale);
        result[j] = clip(rounded(Wide{b[i] - a[i]} * gain[j], 23) * scale);
    }
    return result;
}

template<std::size_t N>
Block<N> modulate(std::span<const Sample, N> bands, const Block<N>& gain) noexcept {
    Wide magnitude{};
    for (const auto band : bands) magnitude += std::abs(Wide{band});
    const bool rescale = magnitude > (1 << 22);
    Block<N> x{};
    for (unsigned i = 0; i < N; ++i)
        x[i] = rescale ? rounded(bands[i], 2) : bands[i];
    return type_iv(x, gain, rescale ? 4 : 1);
}
} // namespace

template<std::size_t N>
void CoreSynthesisHistory<N>::filter(const Block<N>& x, const Block<16 * N>& taps,
                                     unsigned fractional_bits, std::span<Sample, N> pcm) noexcept {
    auto& phase = history_[cursor_];
    for (unsigned i = 0; i < N / 2; ++i) {
        const auto j = N - 1 - i;
        phase.difference[i] = clip(x[i] - x[j]);
        phase.sum[i] = clip(x[i] + x[j]);
        Wide left{}, right{}, next_left{}, next_right{};
        for (unsigned k = 0; k < taps.size(); k += 2 * N) {
            const auto& row = history_[(cursor_ + k / N) % 16];
            left += Wide{row.difference[i]} * taps[k + i];
            right -= Wide{row.difference[i]} * taps[k + j];
            next_left -= Wide{row.sum[i]} * taps[k + N + i];
            next_right -= Wide{row.sum[i]} * taps[k + N + j];
        }
        // Each half of the polyphase contribution rounds independently.
        pcm[i] = clip(pending_[i] + rounded(left, fractional_bits));
        pcm[j] = clip(pending_[j] + rounded(right, fractional_bits));
        pending_[i] = rounded(next_left, fractional_bits);
        pending_[j] = rounded(next_right, fractional_bits);
    }
    cursor_ = (cursor_ + 15) % 16;
}

void CoreSynthesis::synthesize(std::span<const Sample, 32> bands, bool perfect,
                               std::span<Sample, 32> pcm) noexcept {
    history_.filter(modulate(bands, gain32), perfect ? perfect_fir : nonperfect_fir, 21, pcm);
}

#ifdef OOA_HAVE_DTS_X96
void CoreSynthesis96::synthesize(std::span<const Sample, 64> bands,
                                 std::span<Sample, 64> pcm) noexcept {
    history_.filter(modulate(bands, gain64), x96_fir, 20, pcm);
}
#endif

} // namespace ooa::dts
