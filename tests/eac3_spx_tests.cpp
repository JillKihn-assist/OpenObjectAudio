// SPDX-License-Identifier: Apache-2.0
#include "../src/backends/eac3_spx.hpp"
#include "../src/backends/native_eac3.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa::eac3;

void translation_and_notches() {
    AudioBlock block{};
    block.fbw = 3;
    block.channels = 4;
    auto& s = block.spx;
    s.copy_bin = 25;
    s.start_bin = 49;
    s.end_bin = 133;
    s.count = 4;
    s.widths = {12, 24, 36, 12};
    s.active[1] = s.active[3] = true;
    s.channel[3].attenuation = 14;
    Spectrum input{};
    for (unsigned ch : {1u, 3u}) {
        auto& c = s.channel[ch].coords;
        const unsigned master = ch == 1 ? 0 : 2;
        c[0] = {master, 4, 0, 31, 55, 133};
        c[1] = {master, 3, 2, 31, 73, 133};
        c[2] = {master, 15, 1, 31, 103, 133};
        c[3] = {master, 7, 0, 31, 127, 133};
        for (unsigned b = 25; b < 49; ++b)
            input[ch][b] = static_cast<float>(b) * (ch == 1 ? 1.f : -1.f) / 64;
    }
    input[0].fill(0.25f); // coupling, inactive channel and LFE remain intact
    input[2].fill(-0.5f);
    input[4].fill(0.125f);

    // Seven 12-bin subbands. The second band restarts early. The third
    // wraps inside its span, leaving the fourth an exact 12-bin fit.
    constexpr std::array<unsigned, 7> source{25, 25, 37, 25, 37, 25, 37};
    constexpr std::array<float, 7> scale{1, 3, 3, 0x1p-12f, 0x1p-12f, 0x1p-12f, 0.125f};
    auto expected = input;
    for (unsigned ch : {1u, 3u})
        for (unsigned i = 0; i < source.size(); ++i)
            for (unsigned j = 0; j < 12; ++j)
                expected[ch][49 + 12 * i + j] = input[ch][source[i] + j] * scale[i] / (ch == 1 ? 1 : 64);

    constexpr std::array<float, 5> taps{0.5f, 0.25f, 0.125f, 0.25f, 0.5f};
    for (unsigned center : {49u, 61u, 85u})
        for (unsigned j = 0; j < taps.size(); ++j)
            expected[3][center - 2 + j] *= taps[j];

    Noise noise, reference;
    apply_spx(block, noise, input);
    if (input != expected) throw std::runtime_error("SPX translation, coordinate gain or wrap attenuation");
    // Each generated bin advances the common noise stream even at zero blend.
    for (unsigned i = 0; i < 2 * 84; ++i) (void)reference.next();
    if (noise.next() != reference.next()) throw std::runtime_error("SPX noise cursor");
}

void noise_and_coordinate_reuse() {
    AudioBlock block{};
    block.fbw = block.channels = 1;
    auto& s = block.spx;
    s.copy_bin = 37;
    s.start_bin = 49;
    s.end_bin = 97;
    s.count = 1;
    s.widths[0] = 48;
    s.active[1] = true;
    s.channel[1].attenuation = 4;
    // Reuse the factor sent for a 36-bin band, now spanning 48 bins.
    s.channel[1].coords[0] = {0, 4, 0, 10, 67, 85};
    Spectrum samples{};
    for (unsigned i = 37; i < 49; ++i) samples[1][i] = i % 2 ? 1.5f : -1.f;
    Noise noise, reference;
    apply_spx(block, noise, samples);

    // The repeated alternating signal has mean-square 1.625 before filtering.
    constexpr double ratio = 67.0 / 85 - 10.0 / 32;
    constexpr std::array<double, 3> notch{0.5, 0.629960525, 0.793700526};
    for (unsigned i = 0; i < 48; ++i) {
        const double tone = (i % 2 ? -1.0 : 1.5) * (i < notch.size() ? notch[i] : 1.0);
        const double uniform = static_cast<std::int32_t>(reference.next()) / 2147483648.0;
        const double expected = tone * std::sqrt(1 - ratio) - uniform * std::sqrt(3 * 1.625 * ratio);
        if (!(std::abs(samples[1][49 + i] - expected) < 2e-6))
            throw std::runtime_error("SPX RMS, coordinate reuse or noise scaling");
    }
}

// A 73-bin mono base with SPX and its equivalent directly coded 133-bin
// signal. The six blocks reuse the first strategy and spectral coordinates.
std::vector<std::uint8_t> mono_frame(bool extend) {
    std::vector<std::uint8_t> frame(2048);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        eac3_fixture::write(frame, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 1023); // independent 0, 1024 words
    put(8, 0x32); // 48 kHz, six blocks, mono
    put(5, 16);
    put(5, 31);
    put(4, 0); // compression and optional BSI
    put(2, 2); // AC-3 exponent strategy, AHT off
    put(10, extend); // only SPX attenuation enabled
    put(12, 3 << 10); // D45 followed by five reuses
    put(5, 0);
    put(10, 1023); // all bins use direct 16-bit mantissas
    if (extend) put(6, 32 + 14);
    put(1, 0);

    const unsigned count = extend ? 73 : 133;
    for (int block = 0; block < 6; ++block) {
        put(1, 0); // dynrnge
        put(1, extend && !block); // spxinu or spxstre
        if (extend && !block) {
            put(2, 0); // source starts at 25
            put(3, 2); // insert at 73
            put(3, 3); // end at 133
            put(1, 0); // default widths 12, 12, 12, 24
            put(5, 31); // pure translation
            put(2, 0);
            for (unsigned exponent : {4u, 5u, 3u, 6u}) put(6, exponent << 2);
        } else if (extend) {
            put(1, 0); // reuse coordinates
        }
        if (!block) {
            if (!extend) put(6, 20);
            put(4, 0);
            for (unsigned bin = 1; bin < count; bin += 12) put(7, 62);
            put(2, 0);
        }
        put(1, 0); // converter SNR
        std::array<int, 133> bins{};
        for (unsigned i = 25; i < 73; ++i)
            bins[i] = 64 * ((static_cast<int>(i) + block) % 9 - 4);
        if (!extend) {
            for (unsigned i = 0; i < 12; ++i) {
                bins[73 + i] = bins[25 + i];
                bins[85 + i] = bins[37 + i] / 2;
                bins[97 + i] = bins[49 + i] * 2;
            }
            for (unsigned i = 0; i < 24; ++i) bins[109 + i] = bins[25 + i] / 4;
            for (unsigned center : {73u, 109u}) {
                bins[center - 2] /= 2;
                bins[center - 1] /= 4;
                bins[center] /= 8;
                bins[center + 1] /= 4;
                bins[center + 2] /= 2;
            }
        }
        for (unsigned i = 0; i < count; ++i) put(16, static_cast<unsigned>(bins[i]));
    }
    eac3_fixture::update_crc(frame);
    return frame;
}

void equivalent_pcm() {
    const auto decode = [](const std::vector<std::uint8_t>& bytes) {
        Header header;
        Regions regions;
        NativePcm decoder;
        if (!parse_header(bytes, header) || !valid_crc(bytes) ||
            decoder.read(bytes, header, regions, true) != ParseStatus::ok)
            throw std::runtime_error("SPX equivalence frame rejected");
        return std::vector<float>(decoder.plane(0), decoder.plane(0) + 1536);
    };
    const auto actual = decode(mono_frame(true));
    const auto reference = decode(mono_frame(false));
    if (actual != reference || std::ranges::all_of(actual, [](float v) { return v == 0; }))
        throw std::runtime_error("SPX and directly coded spectrum produce different PCM");
}
} // namespace

int main() {
    try {
        translation_and_notches();
        noise_and_coordinate_reuse();
        equivalent_pcm();
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "%s\n", ex.what());
        return 1;
    }
}
