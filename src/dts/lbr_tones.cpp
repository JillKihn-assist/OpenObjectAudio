// SPDX-License-Identifier: Apache-2.0
#include "lbr_tones.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace ooa::dts::lbr {
namespace {

// Table 9-13 delays tonal data by 11 subframes. The hybrid filterbank
// processes two MDCT blocks per subframe. The longest envelope has 63
// nonzero blocks and consequently extends into the next two access units.
constexpr unsigned blocks = 32, delay = 22;
constexpr unsigned tail_blocks = delay + 63 - blocks;
using Scales = std::array<unsigned, 6>;

Scales read_scales(Bits& bits) {
    Scales scales;
    for (auto& scale : scales) scale = bits.read(6);
    return scales;
}

void finish(Bits& bits) {
    bits.align();
    if (bits.remaining()) throw std::string_view("invalid_dts_lbr_tonal_size");
}

unsigned read_distance(Bits& bits, unsigned group) {
    const auto code = bits.variable(tables::prsDist[4 - group]);
    if (code >= 44) throw std::string_view("invalid_dts_lbr_tonal_distance");
    // Table 9-17. The four direct symbols advance time by one or eight
    // slots, or advance frequency by one or two lines. Subsequent groups
    // of four symbols double the span covered by each code.
    const auto width = code >> 2;
    const auto base = (4u + (code & 3u)) << width;
    return base - 4 + bits.read(width);
}

const auto sine = [] {
    std::array<double, 64> values{};
    for (unsigned i = 0; i < values.size(); ++i)
        values[i] = std::sin(std::numbers::pi * i / 32);
    return values;
}();

void synthesize(std::span<float> current, std::span<float> tail, unsigned group,
                unsigned slot, unsigned frequency, unsigned level, unsigned phase) {
    const auto bins = current.size() / blocks;
    const auto hop = 2u << group;
    const auto center = frequency / hop;
    const auto step = 16u >> group;
    const auto fraction = (frequency % hop) * step;
    const auto& correction = tables::correction[fraction];
    const auto amplitude = tables::linearAmplitude[level];

    // §9.6.2.3.3 in 1/64 turns. With the half-bin IMDCT convention,
    // initial phase is 5π/4 - center·π/2 - phase·π/4. One block
    // rotates by -π times the fractional-bin frequency.
    const auto rotation = (frequency * step) & 63u;
    auto angle = (40u - 16 * center - 8 * phase) & 63u;
    for (unsigned i = 1; i < 2 * hop; ++i) {
        angle = (angle - rotation) & 63u;
        const auto gain = amplitude * tables::wavSynEnvelope[i * step - 1];
        const auto block = delay + slot * hop + i - 1;
        auto lines = block < blocks ? current.subspan(block * bins, bins)
                                    : tail.subspan((block - blocks) * bins, bins);
        // The DC-centred kernel is one-sided. For higher centres the
        // half-bin MDCT basis folds line -1 to 0, -2 to 1, etc.
        for (unsigned j = center == 0 ? 5 : 0; j < 11; ++j) {
            const auto bin = center + j < 5 ? 4 - (center + j) : center + j - 5;
            const auto quadrature = (angle + 16 * j - 80) & 63u;
            lines[bin] += static_cast<float>(gain * correction[j] * sine[quadrature]);
        }
    }
}

void decode_group(Bits& bits, unsigned group, const Scales& scales, unsigned channels, unsigned retained,
                  std::span<float> output, std::span<float> tail) {
    const auto size = output.size() / retained;
    const auto pending = tail.size() / retained;
    unsigned slot = 0, frequency = 0;
    while (slot < (16u >> group)) {
        const auto distance = read_distance(bits, group);
        if (distance < 2) {
            slot += distance == 0 ? 1 : 8;
            frequency = 0;
            continue;
        }
        frequency += distance - 1;
        const auto center = frequency >> (group + 1);
        if (center + 5 >= size / blocks)
            throw std::string_view("invalid_dts_lbr_tonal_frequency");
        const auto primary = bits.read(static_cast<unsigned>(std::bit_width(channels - 1)));
        if (primary >= channels) throw std::string_view("invalid_dts_lbr_tonal_channel");
        const auto band = static_cast<unsigned>(std::bit_width(center >> 2));
        const auto level = bits.variable(tables::tnlScf) + scales[band];
        if (level >= tables::linearAmplitude.size())
            throw std::string_view("invalid_dts_lbr_tonal_level");
        const auto phase = bits.read(3);
        for (unsigned ch = 0; ch < channels; ++ch) {
            unsigned attenuation = 0, offset = 0;
            if (ch != primary) {
                if (!bits.read(1)) continue;
                attenuation = bits.variable(tables::dAmp);
                offset = bits.variable(tables::dPh);
                if (attenuation > level || offset >= 8)
                    throw std::string_view("invalid_dts_lbr_tonal_difference");
            }
            // A tone led by a bed channel may also have a mix contribution.
            // Consume all differential fields before selecting synthesis lanes.
            if (ch >= retained) continue;
            synthesize(output.subspan(ch * size, size), tail.subspan(ch * pending, pending),
                       group, slot, frequency, level - attenuation, (phase - offset) & 7u);
        }
    }
}

} // namespace

void Tones::decode(const Chunks& chunks, unsigned channels, std::span<float> output, Mix mix) {
    const auto retained = mix == Mix::embedded_stereo ? 2u : channels;
    const auto size = output.size() / retained;
    const auto pending = size / blocks * tail_blocks;
    tail_.resize(retained * pending);
    for (unsigned ch = 0; ch < retained; ++ch) {
        auto plane = std::span(tail_).subspan(ch * pending, pending);
        std::copy_n(plane.begin(), size, output.subspan(ch * size).begin());
        const auto rest = plane.subspan(size);
        std::copy(rest.begin(), rest.end(), plane.begin());
        std::ranges::fill(plane.last(size), 0.0f);
    }

    // Tables 9-14 to 9-17. The combined form packs longest group first,
    // with six inline scale factors only for tnlScf_ID.
    if (!chunks[16].empty() || !chunks[22].empty()) {
        if ((!chunks[16].empty() && !chunks[22].empty()) || !chunks[14].empty())
            throw std::string_view("invalid_dts_lbr_tonal_combination");
        Bits bits(chunks[22].empty() ? chunks[16] : chunks[22]);
        const auto scales = chunks[22].empty() ? Scales{} : read_scales(bits);
        for (unsigned id = 0; id < 5; ++id) {
            if (!chunks[17 + id].empty() || !chunks[23 + id].empty())
                throw std::string_view("invalid_dts_lbr_tonal_combination");
            decode_group(bits, 4 - id, scales, channels, retained, output, tail_);
        }
        finish(bits);
        return;
    }

    Scales scales{};
    if (!chunks[14].empty()) {
        Bits bits(chunks[14]);
        scales = read_scales(bits);
        finish(bits);
    }
    // Keep the combined form's summation order for coincident tones.
    for (unsigned id = 0; id < 5; ++id) {
        const unsigned group = 4 - id;
        const auto a = chunks[17 + group], b = chunks[23 + group];
        if (a.empty() && b.empty()) continue;
        if (!a.empty() && !b.empty()) throw std::string_view("invalid_dts_lbr_tonal_combination");
        Bits bits(a.empty() ? b : a);
        decode_group(bits, group, scales, channels, retained, output, tail_);
        finish(bits);
    }
}

} // namespace ooa::dts::lbr
