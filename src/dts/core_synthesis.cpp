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

// TS 102 114 C.3.6 and D.8. Fold the synthesis gain 128 sqrt(2) into
// Q21 FIR taps. The normalized square root has 23 fractional bits.
constexpr Block<512> fir(const std::array<double, 512>& coefficients) {
    Block<512> taps{};
    constexpr double gain = static_cast<float>(std::numbers::sqrt2) * (1 << 28);
    for (std::size_t i = 0; i < taps.size(); ++i) {
        const double scaled = coefficients[i] * gain;
        taps[i] = static_cast<Sample>(scaled + (scaled < 0 ? -0.5 : 0.5));
    }
    return taps;
}

constexpr auto nonperfect_fir = fir(tables::nonperfect);
constexpr auto perfect_fir = [] {
    auto taps = fir(tables::perfect);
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
const auto gain8 = gains<8>(0.5);
const auto gain16 = gains<16>(0.5);
const auto gain32 = gains<32>(0.125);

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

// C.3.6 is a DCT-IV divided by four. Split adjacent band pairs into
// 16-point DCT-IV and DCT-III inputs, then factor each into 8-point sums.
Block<32> modulate(std::span<const Sample, 32> bands) noexcept {
    Wide magnitude{};
    for (const auto band : bands) magnitude += std::abs(Wide{band});
    const bool rescale = magnitude > (1 << 22);
    Block<32> x{};
    for (unsigned i = 0; i < 32; ++i)
        x[i] = rescale ? rounded(bands[i], 2) : bands[i];

    Block<16> a{}, b{};
    for (unsigned i = 0; i < 16; ++i) {
        a[i] = x[2 * i] + x[2 * i + 1];
        b[i] = x[2 * i] + (i ? x[2 * i - 1] : 0);
    }
    Block<8> u{}, v{}, even{}, odd{};
    for (unsigned i = 0; i < 8; ++i) {
        // Four positive full-scale inputs round up to 2^23 after rescaling.
        u[i] = clip(a[2 * i] + a[2 * i + 1]);
        v[i] = clip(a[2 * i] + (i ? a[2 * i - 1] : 0));
        even[i] = b[2 * i];
        odd[i] = clip(b[2 * i + 1] + (i ? b[2 * i - 1] : 0));
    }
    u = transform(dct_iv, u);
    v = transform(dct_iii, v);
    even = transform(dct_iii, even);
    odd = transform(dct_iii, odd);
    for (unsigned i = 0; i < 8; ++i) {
        const auto j = 15 - i;
        a[i] = clip(rounded(Wide{u[i] + v[i]} * gain16[i], 23));
        a[j] = clip(rounded(Wide{v[i] - u[i]} * gain16[j], 23));
        const auto term = rounded(Wide{odd[i]} * gain8[i], 23);
        b[i] = clip(even[i] + term);
        b[j] = clip(even[i] - term);
    }
    const int scale = rescale ? 4 : 1;
    for (unsigned i = 0; i < 16; ++i) {
        const auto j = 31 - i;
        x[i] = clip(rounded(Wide{a[i] + b[i]} * gain32[i], 23) * scale);
        x[j] = clip(rounded(Wide{b[i] - a[i]} * gain32[j], 23) * scale);
    }
    return x;
}
} // namespace

void CoreSynthesis::synthesize(std::span<const Sample, 32> bands, bool perfect,
                               std::span<Sample, 32> pcm) noexcept {
    const auto& taps = perfect ? perfect_fir : nonperfect_fir;
    const auto x = modulate(bands);
    auto& phase = history_[cursor_];
    for (unsigned i = 0; i < 16; ++i) {
        const auto j = 31 - i;
        phase.difference[i] = clip(x[i] - x[j]);
        phase.sum[i] = clip(x[i] + x[j]);
        Wide left{}, right{}, next_left{}, next_right{};
        for (unsigned k = 0; k < 512; k += 64) {
            const auto& row = history_[(cursor_ + k / 32) % 16];
            left += Wide{row.difference[i]} * taps[k + i];
            right -= Wide{row.difference[i]} * taps[k + j];
            next_left -= Wide{row.sum[i]} * taps[k + 32 + i];
            next_right -= Wide{row.sum[i]} * taps[k + 32 + j];
        }
        // Each half of the 64-sample contribution rounds independently.
        pcm[i] = clip(pending_[i] + rounded(left, 21));
        pcm[j] = clip(pending_[j] + rounded(right, 21));
        pending_[i] = rounded(next_left, 21);
        pending_[j] = rounded(next_right, 21);
    }
    cursor_ = (cursor_ + 15) % 16;
}

} // namespace ooa::dts
