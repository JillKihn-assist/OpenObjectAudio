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
void read_quotas(Stream& s, std::string_view code, const Stream* prev, unsigned bytes) {
    dts_fixture::Bits packet;
    for (char c : code)
        if (c != ' ') packet.put(1, c == '1');
    CHECK(packet.data.size() <= bytes);
    packet.data.resize(bytes);
    Bits input(packet.data);
    s.predictive = prev != nullptr;
    const auto& config = tables::bands(s.rate);
    for (unsigned b = 0; b < s.effective_bands; ++b) {
        s.alloc_max[b] = static_cast<int>(config.alloc_max[b] * s.active +
                                          (s.channels == 2 ? config.size[b] : 0));
        s.alloc_min[b] = static_cast<int>(std::max(s.channels, config.alloc_min[b]));
    }
    read_allocation(input, s, prev);
    CHECK(input.used() == packet.count);
}

Stream decode(std::string_view code, unsigned channels = 1, const Stream* prev = nullptr,
              unsigned bytes = 10, Prediction prediction = Prediction::uniform11) {
    Stream s{.channels = channels, .effective_bands = 17, .options = {.prediction = prediction},
             .active = channels};
    for (unsigned b = 0; b < s.effective_bands; ++b)
        s.lognorm[0][b] = tables::bands(s.rate).log_size[b] / 2;
    ++s.lognorm[0][1]; // The second band has twice its neighbours' RMS.
    read_quotas(s, code, prev, bytes);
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

void masking() {
    // 44.1 kHz, bands 6..10 all have 16 bins. The first eleven bands
    // carry unit RMS, optionally with a one-octave peak. Enumerating
    // the 8192 Q10 intercepts gives the budgets below.
    const auto quotas = [](std::string_view code, int peak) {
        Stream s{.rate = 44100, .effective_bands = 17};
        for (unsigned b = 0; b < s.effective_bands; ++b)
            s.lognorm[0][b] = b < 6 ? 1.5 : b < 11 ? 2. : b < 14 ? 2.5 : 2.78125;
        if (peak >= 0) ++s.lognorm[0][static_cast<unsigned>(peak)];
        read_quotas(s, code, nullptr, 30);
        CHECK(s.coded_bands == 11);
        return s.alloc;
    };
    CHECK((quotas("0110 00 1 1", -1) == Bands<int>{18,17,17,16,16,15,29,28,27,25,24}));
    // Model 2 subtracts a six-bit step from the 16-bit adjustment.
    CHECK((quotas("0110 100 1 0000", 9) == Bands<int>{17,17,16,15,15,14,27,26,25,34,22}));
    // Model 3: 11 zero residuals, k=0. The peak raises the estimated
    // description cost from 11 to 14 bits, giving the curve 218 bits.
    CHECK((quotas("0110 101 1 1 11111111111", 10) == Bands<int>{16,16,15,14,14,13,25,24,23,22,36}));
}

void envelope_masking() {
    // The first 17 bands at 44.1 kHz span 8, 16, 32 or 48 bins. The
    // exact rational weights give 2.5 and 8.4375 extra bits on
    // the first two rises. Bands 3 and 4 both fall below unit RMS.
    // The floored increments total 99 bits. Of the 1,032 payload bits,
    // the remaining 933 give a maximum Q10 intercept of 3,529.
    Stream mono{.rate = 44100, .effective_bands = 17};
    mono.options.masking = Masking::envelope;
    mono.lognorm[0] = {3.25, 3.75, 5.125, 0.25, 1, 4, 6, 7.25, 1.5, 5.25, 7, 4, 6.75, 8, 4, 7.5, 9};
    read_quotas(mono, "0000 00 1 1", nullptr, 130);
    CHECK((mono.alloc == Bands<int>{27,28,34,25,25,31,62,59,44,52,56,82,90,83,111,116,107}));

    // Model 3 estimates 34 description bits for the same envelope.
    // Seventeen zero deltas retain the reference curve (intercept 3,433).
    read_quotas(mono, "0000 101 1 1 11111111111111111", nullptr, 130);
    CHECK((mono.alloc == Bands<int>{26,28,33,24,24,30,60,57,43,51,54,79,87,80,107,112,103}));

    // On bands 2 and 3 the quieter right channel exceeds its envelope by more.
    // Per-channel envelopes give maxima 0,22,27,29,27. Scaling by 66/105
    // and removing the model-2 step leaves 0,7,10,12,10 (intercept 1,927).
    Stream pair{.channels = 2, .effective_bands = 17, .active = 2};
    pair.options.masking = Masking::envelope;
    pair.lognorm[0] = {5.5, 7.75, 6, 8.25, 9.75};
    pair.lognorm[1] = {1, 1, 4.25, 5.5, 4.5};
    read_quotas(pair, "1100 0000 11 100 1 0000", nullptr, 24);
    CHECK((pair.alloc == Bands<int>{30,35,37,38,34}));

    // A right-only signal still has 16 stream bins per band. The 87.5-bit
    // rise is capped at 76 before scaling 0,76,47,0,45 to the 70-bit limit.
    Stream right{.channels = 2, .effective_bands = 17, .coding_mode = 3, .first = 1, .active = 1};
    right.options.masking = Masking::envelope;
    right.lognorm[1] = {1, 10.25, 9.5, 3, 9.75};
    read_quotas(right, "1100 0000 00 1 1", nullptr, 25);
    CHECK((right.alloc == Bands<int>{27,56,43,23,39}));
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

void model_switches() {
    const auto start = decode("11100 101 1 1 111");
    // Parameter delta code 3 maps slope 0 to 3. At that slope a
    // 44-bit foundation is (15,15,14). Residuals -16,+1,-2 are
    // modulo 69, so the first allocation wraps to the maximum.
    const auto basic = decode("1 111 1 011 1 000110 011111 000010 000011", 1, &start, 14);
    CHECK((basic.parameter == 3 && basic.alloc == Bands<int>{68,16,12}));
    // The top pivot is reflected. Codes 1,2,1 map to -1,-1,+1 steps.
    const auto history = decode("1 110 1 01 001 01", 1, &basic);
    CHECK((history.parameter == 10 && history.alloc == Bands<int>{62,10,18}));
    // Model 3 predicts the slope from the reset value 10. Its signed
    // changes apply to the current (22,28,19) curve, even in a P frame.
    const auto primary = decode("1 101 011 1 001 01 1", 1, &history);
    CHECK((primary.parameter == 7 && primary.alloc == Bands<int>{16,34,19}));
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
    masking();
    envelope_masking();
    prediction();
    differential();
    model_switches();
    stereo();
}
