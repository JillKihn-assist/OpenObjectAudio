// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core_lfe.hpp"
#ifdef OOA_HAVE_DTS_HRA
#include "../src/dts/core.hpp"
#include "fixtures/dts_xxch.hpp"
#endif

#include <ooa_dts_tables.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace ooa::dts;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void check_lfe(unsigned mode, unsigned spacing, const std::array<double, 512>& filter,
               std::int32_t impulse_peak) {
    constexpr unsigned frames = 8, samples = 512;
    const auto count = samples / spacing;
    std::vector<std::int32_t> input(frames * count);

    // A half-scale impulse in the final slot peaks in the next frame.
    // Follow with alternating signs, then both saturation limits and silence.
    input[count - 1] = 1 << 22;
    for (unsigned i = 2 * count; i < 3 * count; ++i)
        input[i] = i % 2 ? -157083 : 157082;
    std::fill_n(input.begin() + 3 * count, 2 * count, 8388607);
    std::fill_n(input.begin() + 5 * count, 2 * count, -8388608);

    CoreLfe synth;
    std::array<std::int32_t, frames * samples> pcm{};
    for (unsigned i = 0; i < frames; ++i)
        synth.synthesize(std::span(input).subspan(i * count, count), mode,
                         std::span(pcm).subspan(i * samples, samples));
    CHECK(pcm[samples - spacing + 255] == impulse_peak);
    CHECK(pcm[samples - spacing + 256] == impulse_peak);

    // Direct convolution of the entire stream, independent of frame boundaries.
    std::array<double, frames * samples + 512> reference{};
    for (unsigned i = 0; i < input.size(); ++i)
        for (unsigned j = 0; j < filter.size(); ++j)
            reference[i * spacing + j] += input[i] * filter[j];
    for (unsigned i = 0; i < pcm.size(); ++i)
        CHECK(pcm[i] == static_cast<std::int32_t>(std::clamp(reference[i], -8388608.0, 8388607.0)));
    // A 15-block tail cuts the final 64/128-phase interpolation cycle.
    const auto partial = std::span(input).subspan(2 * count, count);
    CoreLfe full, cut;
    std::array<std::int32_t, samples> normal{};
    std::array<std::int32_t, 15 * 32> tail{};
    full.synthesize(partial, mode, normal);
    cut.synthesize(partial, mode, tail);
    CHECK(std::equal(tail.begin(), tail.end(), normal.begin()));
#ifdef OOA_HAVE_DTS_VQ
    std::array<std::int32_t, 2 * samples> high{};
    std::array<std::int32_t, 2 * 15 * 32> high_tail{};
    if (mode == 1) {
        full.synthesize96(partial, high);
        cut.synthesize96(partial, high_tail);
    } else {
        full.reference96(partial, high);
        cut.reference96(partial, high_tail);
    }
    CHECK(std::equal(high_tail.begin(), high_tail.end(), high.begin()));
    if (mode == 1) {
        CoreLfe high;
        std::array<std::int32_t, samples * 2> doubled{};
        std::int32_t previous{};
        for (unsigned i = 0; i < frames; ++i) {
            high.synthesize96(std::span(input).subspan(i * count, count), doubled);
            for (unsigned j = 0; j < samples; ++j) {
                const auto current = pcm[i * samples + j];
                CHECK(doubled[2 * j] == std::floor((3 * previous + current) * .25 + .5));
                CHECK(doubled[2 * j + 1] == std::floor((previous + 3 * current) * .25 + .5));
                previous = current;
            }
        }
    }
#endif
}

#ifdef OOA_HAVE_DTS_VQ
void double_rate_reference() {
    // The first two Core frames repeat [0, 40, 0, -40] at SCALE7 index 90.
    // Follow with full negative scale and silence to exercise both filter tails.
    std::array<std::int32_t, 32> input{};
    for (unsigned i = 0; i < 16; i += 4) {
        input[i + 1] = 157082;
        input[i + 3] = -157083;
    }
    std::fill_n(input.begin() + 16, 8, -8388608);

    CoreLfe synth;
    std::array<std::int32_t, 4096> pcm{};
    for (unsigned i = 0; i < 4; ++i)
        synth.reference96(std::span(input).subspan(i * 8, 8), std::span(pcm).subspan(i * 1024, 1024));

    // FFmpeg scalar +bitexact, 96 kHz XLL with zero LFE differences.
    constexpr struct { unsigned index; int even, odd; } measured[]{
        {126, 0, 0}, {128, 29, 85}, {482, 6024, 6608}, {824, -86622, -87949},
        {1022, -4249, -2550}, {1024, -850, 850}, {2048, -2376, -3727},
        // These two pairs distinguish either adjacent Q23 interpolation weight.
        {2462, -2485157, -2534360}, {2528, -5929476, -5978799},
        {2700, -8388608, -8388608}, {3072, -8387833, -8386282}, {4094, 0, 0}};
    for (const auto [index, even, odd] : measured) {
        CHECK(pcm[index] == even);
        CHECK(pcm[index + 1] == odd);
    }
    std::array<std::int32_t, 4096> continuous{};
    CoreLfe{}.reference96(input, continuous);
    CHECK(continuous == pcm);
}
#endif

#ifdef OOA_HAVE_DTS_HRA
// Five silent full-band channels, two LFF=1 values per 256 samples.
// The second AU starts while the first pulse is still being synthesized.
dts_fixture::Bytes lfe_packet(unsigned frame, dts_fixture::XxchLayer layer) {
    using namespace dts_fixture;
    constexpr int values[][4]{{0, 40, -40, 0}, {12, 18, 43, -74}, {0, 0, 0, 0}};
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, 15); b.put(14, 191);
    b.put(6, 9); b.put(4, 13); b.put(5, 29);
    b.put(10, 0); b.put(2, 1); b.put(2, 1); b.put(4, 7); b.put(11, 0);
    b.put(4, 1); b.put(3, 4); b.put(25, 0);
    for (unsigned i = 0; i < 5; ++i) b.put(5, 1);
    b.put(25, 0);
    for (unsigned i = 0; i < 10; ++i) b.put(3, 6);
    for (unsigned i = 0; i < 5; ++i) b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < 2; ++sf) {
        b.put(15, 0);
        for (unsigned i = 0; i < 5; ++i) b.put(10, 0);
        for (unsigned i = 0; i < 2; ++i) b.put(8, static_cast<unsigned>(values[frame][2 * sf + i]));
        b.put(8, 90); b.put(16, 0xffff);
    }
    b.data.resize(192);
    const auto exss = xxch_exss(false, xxch({.embedded = false}), layer);
    b.data.insert(b.data.end(), exss.begin(), exss.end());
    return b.data;
}

void extension_lfe() {
    using namespace dts_fixture;
    // FFmpeg 9.1 scalar float output in Q23 units. Core truncates to
    // integer samples before doubling, so allow the endpoint rounding.
    constexpr struct { unsigned index; double single, doubled; } measured[]{
        {128, 83.52, 20.88}, {325, 76795.61, 76295.10}, {511, -82822.09, -82347.45},
        {512, -83402.80, -82967.27}, {749, 37969.82, 37735.46}, {1024, 80653.89, 81717.63},
        {1132, -152055.91, -150941.03}, {1390, -279.72, -298.89}};
    for (const auto rate : {44100u, 48000u}) {
        for (const auto layer : {XxchLayer::xbr, XxchLayer::x96}) {
            const unsigned factor = layer == XxchLayer::x96 ? 2 : 1;
            CoreDecoder decoder(CoreDecoder::Output::hra);
            for (unsigned i = 0; i < 3; ++i) {
                auto bytes = lfe_packet(i, layer);
                if (rate == 44100) bytes = clock_44100(std::move(bytes));
                const auto frame = decoder.decode(bytes);
                CHECK(frame && frame.channels == 8 && frame.speakers.at(3) == ooa::SpeakerRole::lfe);
                CHECK(frame.frames == 512 * factor && frame.sample_rate == rate * factor);
                for (const auto& row : measured) {
                    if (row.index / 512 != i) continue;
                    const double value = frame.pcm.at(row.index % 512 * factor * 8 + 3) * 0x1p23;
                    CHECK(std::abs(value - (factor == 2 ? row.doubled : row.single)) < 1.6);
                }
            }
        }
    }
}
#endif
} // namespace

int main() {
    check_lfe(1, 128, ooa::dts::tables::lfe128, 2877437);
    check_lfe(2, 64, ooa::dts::tables::lfe64, 1438721);
#ifdef OOA_HAVE_DTS_VQ
    double_rate_reference();
#endif
#ifdef OOA_HAVE_DTS_HRA
    extension_lfe();
#endif
}
