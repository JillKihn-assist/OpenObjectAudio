// SPDX-License-Identifier: Apache-2.0
#include "eac3_spx.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace ooa::eac3 {
namespace {

// TS 102 366 E.2.6.3 and E.2.6.4.3. The final factor of 32 adds five
// powers of two to the coordinate, including the denormal exponent code.
float gain(const SpxCoordinate& c) noexcept {
    const float fraction = c.exponent == 15 ? static_cast<float>(c.mantissa) / 4
                                           : static_cast<float>(c.mantissa + 4) / 8;
    return std::ldexp(fraction, 5 - static_cast<int>(c.exponent + 3 * c.master));
}

struct Band {
    unsigned start;
    float rms;
    bool notch;
};

void extend(const SpectralExtension& spx, const SpxChannel& channel,
            Noise& noise, std::span<float> bins) noexcept {
    // E.2.6.4.1–2. Restart at a band boundary if the remaining source is
    // too short. A band wider than the whole source can wrap again inside.
    std::array<Band, 18> bands;
    unsigned source = spx.copy_bin;
    unsigned target = spx.start_bin;
    for (unsigned i = 0; i < spx.count; ++i) {
        const auto width = spx.widths[i];
        const bool wrap = source + width > spx.start_bin;
        if (wrap) source = spx.copy_bin;
        float power = 0;
        for (float& value : bins.subspan(target, width)) {
            if (source == spx.start_bin) source = spx.copy_bin;
            value = bins[source++];
            power += value * value;
        }
        bands[i] = {target, std::sqrt(power / static_cast<float>(width)), i == 0 || wrap};
        target += width;
    }

    // Table E.2.12 follows a geometric progression. Each notch straddles
    // two regions, so complete translation and RMS measurement first.
    if (channel.attenuation) {
        const double unit = std::exp2(-static_cast<double>(*channel.attenuation + 1) / 15);
        const float edge = static_cast<float>(unit);
        const float middle = static_cast<float>(unit * unit);
        const float center = static_cast<float>(unit * unit * unit);
        for (unsigned i = 0; i < spx.count; ++i) {
            if (!bands[i].notch) continue;
            const auto b = bands[i].start;
            bins[b - 2] *= edge;
            bins[b - 1] *= middle;
            bins[b] *= center;
            bins[b + 1] *= middle;
            bins[b + 2] *= edge;
        }
    }

    for (unsigned i = 0; i < spx.count; ++i) {
        const auto& c = channel.coords[i];
        // E.2.6.4.2.1 associates the blend with the transmitted coordinates.
        const float midpoint = static_cast<float>(c.center_bin) / static_cast<float>(c.end_bin);
        const float ratio = std::max(0.f, midpoint - static_cast<float>(c.blend) / 32);
        const float signal = std::sqrt(1.f - ratio);
        // E.2.6.4.2.4 requires unit variance. A signed uniform fraction has
        // variance 1/3. Match the reference PCM polarity for seeded noise.
        const float noise_gain = -bands[i].rms * std::sqrt(3.f * ratio) * 0x1p-31f;
        const float scale = gain(c);
        for (float& value : bins.subspan(bands[i].start, spx.widths[i])) {
            const auto sample = static_cast<std::int32_t>(noise.next());
            value = scale * (value * signal + static_cast<float>(sample) * noise_gain);
        }
    }
}

} // namespace

void apply_spx(const AudioBlock& block, Noise& noise, Spectrum& spectrum) noexcept {
    const auto& spx = block.spx;
    for (unsigned ch = 1; ch <= block.fbw; ++ch)
        if (spx.active[ch]) extend(spx, spx.channel[ch], noise, spectrum[ch]);
}

} // namespace ooa::eac3
