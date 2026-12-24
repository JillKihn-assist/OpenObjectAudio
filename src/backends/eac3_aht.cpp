// SPDX-License-Identifier: Apache-2.0
#include "eac3_aht.hpp"

#ifdef OOA_HAVE_EAC3_AHT_VQ
#include <ooa_eac3_aht.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <numbers>

namespace ooa::eac3 {
namespace {

// TS 102 366 E.2.4.4, Tables E.2.2–5. Gain map and scalar escape codes.
struct AhtSyntax {
    static constexpr unsigned width[]{0, 2, 3, 4, 5, 7, 8, 9, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16};
    Bins shift{}; // log2(Gk), relative to the first coded bin

    bool gains(Bits& bits, std::span<const std::uint8_t> hebap) noexcept {
        const auto mode = bits.read(2);
        const unsigned last = mode == 0 ? 0 : mode == 1 ? 11 : 16;
        unsigned triplet = 0, divisor = 0;
        for (std::size_t i = 0; i < hebap.size(); ++i) {
            if (hebap[i] < 8 || hebap[i] > last) continue;
            if (mode == 3) {
                if (!divisor) {
                    triplet = bits.read(5);
                    if (triplet >= 27) return false;
                    divisor = 9;
                }
                shift[i] = static_cast<std::uint8_t>(triplet / divisor % 3);
                divisor /= 3;
            } else if (bits.read()) {
                shift[i] = static_cast<std::uint8_t>(mode);
            }
        }
        return bits.ok();
    }

    struct Code {
        unsigned raw, length;
        bool escaped;
    };

    static Code scalar(Bits& bits, unsigned m, unsigned attenuation) noexcept {
        const unsigned n = m - attenuation;
        const auto code = bits.read(n);
        if (!attenuation || code != (1u << (n - 1))) return {code, n, false};
        const unsigned large = attenuation == 1 ? m - 1 : m;
        return {bits.read(large), large, true};
    }
};

using Vector = std::array<double, 6>;

// TS 102 366 E.2.4.5. The DC coefficient has unit weight. For all
// other j the weight is sqrt(2) cos(j(2m+1)pi/12). Rows m and 5-m
// differ only in the signs of the odd columns.
Vector inverse(const Vector& x) noexcept {
    constexpr double p = (std::numbers::sqrt3 + 1) / 2;
    constexpr double r = (std::numbers::sqrt3 - 1) / 2;
    constexpr double s = std::numbers::sqrt2;
    const double even = x[0] + x[4] / s;
    const double side = x[2] * (std::numbers::sqrt3 / s);
    const double middle = x[0] - s * x[4];
    const double odd0 = p * x[1] + x[3] + r * x[5];
    const double odd1 = x[1] - x[3] - x[5];
    const double odd2 = r * x[1] - x[3] + p * x[5];
    return {even + side + odd0, middle + odd1, even - side + odd2,
            even - side - odd2, middle - odd1, even + side - odd0};
}

// Tables E.2.5–6. The slopes and offsets are rounded independently
// to signed Q15. At full 16-bit precision Table E.2.6 specifies a=0.
struct Quantizer {
    double slope{}, positive{}, negative{};

    static constexpr double q15(double v) noexcept {
        return static_cast<int>(v * 32768 + (v < 0 ? -0.5 : 0.5)) / 32768.;
    }

    constexpr Quantizer(unsigned m, unsigned shift) noexcept {
        if (!shift) {
            slope = 1 + (m == 16 ? 0 : q15(1. / ((1u << m) - 1)));
            return;
        }
        const auto levels = 1u << (shift == 1 ? m - 1 : m);
        const double step = (shift == 1 ? 1. : 1.5) / (levels - 1);
        slope = 1 + q15(step * (levels / 2) - 1);
        positive = 1. / (1u << shift);
        negative = q15(step - positive);
    }

    double value(AhtSyntax::Code code, unsigned shift) const noexcept {
        const int scale = 1 << (code.length - 1);
        const int word = static_cast<int>(code.raw);
        const double x = static_cast<double>(word < scale ? word : word - 2 * scale) / scale;
        if (shift && !code.escaped) return x / (1u << shift);
        return slope * x + (x < 0 ? negative : positive);
    }
};

} // namespace

ParseStatus decode_aht(Bits& bits, const AudioBlock& block, unsigned channel,
                       AhtState& state, std::array<float, 256>& out) noexcept {
    const auto& source = block.channel[channel];
    auto& pending = state.pending[channel];
    if (block.index) {
        const auto& row = pending[block.index - 1];
        std::copy(row.begin() + source.begin, row.begin() + source.end, out.begin() + source.begin);
        return ParseStatus::ok;
    }

    const auto hebap = std::span(source.bap).subspan(source.begin, source.end - source.begin);
    AhtSyntax syntax;
    if (!syntax.gains(bits, hebap)) return ParseStatus::invalid;
    for (unsigned k = source.begin; k < source.end; ++k) {
        const auto allocation = source.bap[k];
        const auto m = AhtSyntax::width[allocation];
        Vector x{};
        if (allocation >= 8) {
            const auto shift = syntax.shift[k - source.begin];
            const Quantizer quantizer(m, shift);
            for (auto& v : x) v = quantizer.value(AhtSyntax::scalar(bits, m, shift), shift);
        } else if (allocation) {
#ifdef OOA_HAVE_EAC3_AHT_VQ
            const auto& vector = aht_vq::vectors[aht_vq::offsets[allocation] + bits.read(m)];
            for (unsigned j = 0; j < x.size(); ++j) x[j] = vector[j] / 32768.;
#else
            return ParseStatus::unsupported;
#endif
        }
        if (!bits.ok()) return ParseStatus::invalid;
        // Exponents span the entire six-block group. Zero-bit dither is
        // applied separately per output channel after coupling extraction.
        const auto values = inverse(x);
        const double scale = std::ldexp(2., -static_cast<int>(source.exponents[k]));
        out[k] = static_cast<float>(scale * values[0]);
        for (unsigned i = 0; i < pending.size(); ++i)
            pending[i][k] = static_cast<float>(scale * values[i + 1]);
    }
    return ParseStatus::ok;
}

} // namespace ooa::eac3
