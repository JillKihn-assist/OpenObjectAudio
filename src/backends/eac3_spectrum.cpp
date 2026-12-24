// SPDX-License-Identifier: Apache-2.0
#include "eac3_spectrum.hpp"
#include "eac3_aht.hpp"

#include <algorithm>

namespace ooa::eac3 {
namespace {

constexpr float attenuation(unsigned exponent) noexcept {
    return 1.0f / static_cast<float>(1u << exponent);
}

// TS 102 366 §6.3.5. Each symmetric quantizer owns its partial group for
// the whole block, including transitions between individual, coupling and
// LFE channels. Digits are transmitted most significant first.
struct Group {
    unsigned packed{}, place{};

    unsigned pop(Bits& bits, unsigned levels, unsigned width, unsigned first) noexcept {
        if (!place) {
            packed = bits.read(width);
            place = first;
        }
        const auto digit = packed / place;
        packed %= place;
        place /= levels;
        return digit;
    }
};

struct Mantissas {
    Group three, five, eleven;

    bool read(Bits& bits, const BlockChannel& channel, std::array<float, 256>& out) noexcept {
        for (unsigned i = channel.begin; i < channel.end; ++i) {
            const auto bap = channel.bap[i];
            if (!bap) continue; // Zero-bit bins receive dither after channel separation.
            float value;
            if (bap <= 5) {
                // Tables 6.19–6.23: equally spaced levels centred on zero.
                constexpr unsigned levels[] = {0, 3, 5, 7, 11, 15};
                unsigned index;
                switch (bap) {
                case 1: index = three.pop(bits, 3, 5, 9); break;
                case 2: index = five.pop(bits, 5, 7, 25); break;
                case 4: index = eleven.pop(bits, 11, 7, 11); break;
                default: index = bits.read(bap == 3 ? 3 : 4); break;
                }
                const auto n = levels[bap];
                if (index >= n) return false;
                value = static_cast<float>(2 * static_cast<int>(index) + 1 - static_cast<int>(n))
                        / static_cast<float>(n);
            } else {
                // §6.3.2 and Table 6.18: fractional two's complement.
                const unsigned width = bap < 14 ? bap - 1 : bap == 14 ? 14 : 16;
                const int sign = 1 << (width - 1);
                const int raw = static_cast<int>(bits.read(width));
                value = static_cast<float>((raw ^ sign) - sign) / static_cast<float>(sign);
            }
            out[i] = 2.0f * value * attenuation(channel.exponents[i]);
        }
        return bits.ok();
    }
};

// §6.3.4. A uniform signed fraction with the dither gain quantized to
// 181/256 (nearest 8-bit fraction to 1/sqrt(2)). Include the transform scale.
float dither(Noise& noise, unsigned exponent) noexcept {
    const int sample = static_cast<int>(noise.next() >> 8) - (1 << 23);
    return static_cast<float>(sample) * (181.0f * 0x1p-30f) * attenuation(exponent);
}

// §6.4.3. Exponent 15 uses a mantissa with no implicit leading one.
float coordinate(const CouplingCoordinate& code) noexcept {
    const float fraction = code.exponent == 15 ? static_cast<float>(code.mantissa) / 16.0f
                                              : static_cast<float>(code.mantissa + 16) / 32.0f;
    return 8.0f * fraction * attenuation(code.exponent + 3 * code.master);
}

// TS 102 366 V1.4.1 Table E.2.10. Each group of four successive
// amplitude codes repeats the same mantissas one octave lower.
float enhanced_gain(unsigned code) noexcept {
    if (code == 0) return 1.f;
    if (code == 31) return 0.f;
    constexpr float mantissa[]{27, 23, 19, 16};
    return mantissa[(code - 1) % 4] * attenuation(5 + (code - 1) / 4);
}

void decouple(const AudioBlock& block, unsigned ch, Noise& noise, Spectrum& spectrum) noexcept {
    const auto& shared = block.channel[0];
    const auto& cpl = block.cpl;
    unsigned bin = shared.begin;
    for (unsigned band = 0; band < cpl.count; ++band) {
        const auto& code = cpl.coords[ch][band];
        float gain = cpl.enhanced ? enhanced_gain(code.ecplamp) : coordinate(code);
        if (!cpl.enhanced && ch == 2 && cpl.phase_enabled && cpl.phase[band]) gain = -gain;
        const auto end = bin + cpl.widths[band];
        for (; bin < end; ++bin) {
            // Each destination draws its own zero-bit noise, even when
            // several channels share the same exponents and coordinates.
            const float value = !shared.bap[bin] && block.channel[ch].dither
                ? dither(noise, shared.exponents[bin]) : spectrum[0][bin];
            spectrum[ch][bin] = value * gain;
        }
    }
}

void rematrix(const AudioBlock& block, Spectrum& spectrum) noexcept {
    // §6.5.4. Only the common bandwidth below coupling or SPX is coded
    // as sum and difference. The first thirteen bins always remain direct.
    constexpr unsigned edges[] = {13, 25, 37, 61, 253};
    const auto common = std::min(block.channel[1].end, block.channel[2].end);
    for (unsigned band = 0; band < block.rematrix.size(); ++band) {
        if (!block.rematrix[band]) continue;
        const auto end = std::min(edges[band + 1], common);
        for (auto bin = edges[band]; bin < end; ++bin) {
            const float sum = spectrum[1][bin], difference = spectrum[2][bin];
            spectrum[1][bin] = sum + difference;
            spectrum[2][bin] = sum - difference;
        }
    }
}

} // namespace

ParseStatus decode_spectrum(Bits& bits, const AudioBlock& block, AhtState& aht,
                            Noise& noise, Spectrum& spectrum) noexcept {
    spectrum = {};
    Mantissas groups;
    const auto decode = [&](unsigned ch) {
        if (block.channel[ch].aht)
            return decode_aht(bits, block, ch, aht, spectrum[ch]);
        return groups.read(bits, block.channel[ch], spectrum[ch]) ? ParseStatus::ok : ParseStatus::invalid;
    };

    bool shared = false;
    for (unsigned ch = 1; ch <= block.channels; ++ch) {
        auto status = decode(ch);
        if (status != ParseStatus::ok) return status;
        const auto& channel = block.channel[ch];
        if (channel.dither) {
            for (auto bin = channel.begin; bin < channel.end; ++bin)
                if (!channel.bap[bin]) spectrum[ch][bin] = dither(noise, channel.exponents[bin]);
        }
        if (ch <= block.fbw && block.cpl.active[ch]) {
            // The common mantissas follow the first participating channel.
            if (!shared) {
                status = decode(0);
                if (status != ParseStatus::ok) return status;
                shared = true;
            }
            decouple(block, ch, noise, spectrum);
        }
    }
    rematrix(block, spectrum);
    return ParseStatus::ok;
}

} // namespace ooa::eac3
