// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_stream.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace {
using namespace ooa::dts::ace;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// Literal MSB-first codewords. The remaining capacity belongs to the bands.
Stream decode(std::string_view code, unsigned channels = 1, const Stream* prev = nullptr,
              unsigned bytes = 10, Prediction prediction = Prediction::uniform11) {
    dts_fixture::Bits packet;
    for (char c : code)
        if (c != ' ') packet.put(1, c == '1');
    CHECK(packet.data.size() <= bytes);
    packet.data.resize(bytes);
    Bits input(packet.data);
    Stream s;
    s.channels = s.active = channels;
    s.predictive = prev != nullptr;
    s.prediction = prediction;
    s.effective_bands = 17;
    const auto& config = tables::bands(s.rate);
    for (unsigned b = 0; b < s.effective_bands; ++b) {
        s.alloc_max[b] = static_cast<int>(config.alloc_max[b] * channels +
                                          (channels == 2 ? config.size[b] : 0));
        s.alloc_min[b] = static_cast<int>(std::max(channels, config.alloc_min[b]));
        s.lognorm[0][b] = config.log_size[b] / 2;
    }
    ++s.lognorm[0][1]; // The second band has twice its neighbours' RMS.
    read_allocation(input, s, prev);
    CHECK(input.used() == packet.count);
    return s;
}

void prediction() {
    const auto ref = decode("11100 110 1 001 1 01");
    CHECK(ref.parameter == 10);
    // The two alphabets both map a zero delta back to the reference.
    // Truncated unary omits the stop bit for its final symbol (20).
    const auto standard = decode("1 01 000 0000", 1, &ref);
    const auto unary = decode("1 01 1 0000", 1, &ref, 10, Prediction::unary21);
    CHECK(standard.parameter == 10 && unary.parameter == 10);
    const auto low = decode("1 01 00000000000000000000 0000", 1, &ref, 10, Prediction::unary21);
    const auto high = decode("1 01 00000000000000000001 0000", 1, &ref, 10, Prediction::unary21);
    CHECK(low.parameter == 0 && high.parameter == 20);
    CHECK(low.alloc[2] > high.alloc[2]);
    // Reflect the alphabet when the predictor is at the upper boundary.
    CHECK(decode("1 01 01 0000", 1, &high, 10, Prediction::unary21).parameter == 19);
}

void curves() {
    // 14 inactive bands, slope 82/1024. The first three bands have eight
    // bins each. An isolated one-octave peak adds eight bits in model 0.
    for (const auto& [code, expected] : {
             std::pair{"11100 00 1 1", std::array{22,29,20}},       // No extra steps.
             std::pair{"11100 01 1 0001 01", std::array{27,20,19}}, // One six-bit step on the first band.
             std::pair{"11100 100 1 0000", std::array{22,24,21}},   // Remove six of the eight peak bits.
             std::pair{"11100 101 1 1 111", std::array{20,28,19}},  // Four estimated description bits, zero deltas.
         }) {
        const auto s = decode(code);
        CHECK(s.coded_bands == 3);
        CHECK(std::equal(expected.begin(), expected.end(), s.alloc.begin()));
        CHECK(std::all_of(s.alloc.begin() + 3, s.alloc.end(), [](int x) { return x == 0; }));
    }
    // A single band saturates just below eight bits per bin.
    CHECK(decode("11110 01 1 0000", 1, nullptr, 80).alloc[0] == 63);
}

void differential() {
    // No previous allocation. The symbols 2, 0 and 1 represent unsigned
    // steps from zero with a guaranteed bit added to each quota.
    auto prev = decode("11100 110 1 001 1 01");
    CHECK(prev.model == 4 && prev.alloc[0] == 13 && prev.alloc[1] == 1 && prev.alloc[2] == 7);
    // Preserve the full prediction reference after first refinement.
    prev.refinement[0] = 3;
    prev.alloc[0] -= 3;
    const auto next = decode("1 110 1 1 01 001", 1, &prev);
    CHECK(next.coded_bands == 3 && next.alloc[0] == 13 && next.alloc[1] == 7 && next.alloc[2] == 1);
    // Quantization by 8, Golomb k=3 over nine values degenerates to
    // truncated binary. The last symbol consumes an additional bit.
    const auto zero = decode("11100 111 0 0001 011 011 100 1111");
    CHECK(zero.model == 5 && zero.alloc[0] == 24 && zero.alloc[1] == 32 && zero.alloc[2] == 64);
    // Basic foundation 63, quantized by 2, negative Rice delta -1.
    const auto basic = decode("11110 111 1 1 01 00101 00001", 1, nullptr, 24);
    CHECK(basic.model == 5 && basic.alloc[0] == 60);

    // End the payload immediately after the differential model selector.
    // The header alone cannot supply the next Golomb parameter.
    try {
        (void)decode("11110 110", 1, nullptr, 1);
        throw std::runtime_error("accepted missing delta parameter");
    } catch (std::string_view error) {
        CHECK(error == "short_ace_payload");
    }
}

void stereo() {
    // Three MS-mono bands. Only regions 0 and 2 contain an LR decision,
    // so region 1 has no allocation mode in the bitstream.
    const auto s = decode("0000 0011 0 0111 11111111 10 0 1 00 1 11 01 1 0000", 2);
    CHECK(s.coded_bands == 17 && s.ms_mono == 3);
    CHECK(s.stereo[0] == 2 && s.stereo[1] == 3 && s.stereo[12] == 3 && s.stereo[13] == 2);
    CHECK(s.stereo[14] == 1 && s.stereo[16] == 1);
    CHECK(s.lr_mode[0] == 1 && s.lr_mode[1] == 0 && s.lr_mode[2] == 4);
    const auto shared = decode("0000 11111 01 1 0000", 2);
    CHECK(shared.ms_mono == 17 && shared.stereo[0] == 1 && shared.stereo[16] == 1);
    const auto silent = decode("11111", 2);
    CHECK(silent.coded_bands == 0 && silent.alloc[0] == 2 && silent.alloc[16] == 2);
    const auto empty = decode("11111", 2, nullptr, 1);
    CHECK(empty.coded_bands == 0 && empty.alloc[0] == 0 && empty.alloc[16] == 0);
}
} // namespace

int main() {
    curves();
    prediction();
    differential();
    stereo();
}
