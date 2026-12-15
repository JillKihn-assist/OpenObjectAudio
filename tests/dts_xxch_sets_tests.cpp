// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xbr.hpp"
#include "fixtures/dts_xxch.hpp"

#include <cmath>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_fixture;
using namespace dts_fixture::xxch_sets;
using dts::CoreDecoder;
using enum SpeakerRole;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

Bytes packet(const Bytes& payload, bool lfe_present = true, XxchLayer layer = XxchLayer::none) {
    auto unit = core(192, true, 2, 13, lfe_present);
    const auto extra = xxch_exss(false, payload, layer, true, lfe_present);
    unit.insert(unit.end(), extra.begin(), extra.end());
    return unit;
}

DtsPcmResult decode(const Bytes& payload, bool lfe_present = true) {
    return CoreDecoder{CoreDecoder::Output::hra}.decode(packet(payload, lfe_present));
}

int q23(const DtsPcmResult& frame, unsigned i, unsigned ch) {
    return static_cast<int>(frame.pcm.at(i * frame.channels + ch) * 0x1p23f);
}

void packing() {
    const auto pair = xxch({.embedded = false});
    const auto plain = decode(pair);
    const std::vector<SpeakerRole> order{front_left, front_right, centre, lfe, side_left, side_right,
                                         rear_left, rear_right};
    CHECK(plain && plain.speakers == order && plain.frames == 512 && plain.channels == 8);
    // Independent FFmpeg 9.1 +bitexact reference for the single-set AU,
    // rearranged to side-before-rear output order.
    constexpr int reference[]{177212, 265818, 88606, 19117, 354424, 443030, 822091, -356384};
    for (unsigned ch = 0; ch < 8; ++ch) CHECK(q23(plain, 250, ch) == reference[ch]);

    auto padded = group(left);
    padded.push_back(0x55); // Reserved data inside the first declared set.
    const auto split = extension(padded, group(right));
    const auto swapped = extension(group(right, {55, 0x400, {119}, false}, false), group(left, {}, false), false);
    for (bool embedded : {false, true}) {
        const auto wrap = [&](const auto& data) { return embedded ? xxch_core(data) : packet(data); };
        CoreDecoder baseline{CoreDecoder::Output::hra}, actual{CoreDecoder::Output::hra};
        // Filter history must stay with Lsr/Rsr even when the sets move.
        for (const auto& data : {split, swapped, pair, swapped, split}) {
            const auto expected = baseline.decode(wrap(pair));
            const auto got = actual.decode(wrap(data));
            CHECK(expected && got && !got.compatibility_fallback && got.profile == DtsPcmProfile::hd_hra);
            CHECK(got.speakers == order && got.sample_rate == 48000 && got.frames == 512);
            CHECK(got.pcm == expected.pcm);
        }
    }
}

// The products in this fixture fit exactly in binary64. Evaluate the
// signed fixed-point rounding independently of the decoder's shifts.
int rounded(int sample, int weight, int fractional) {
    return static_cast<int>(std::floor(std::ldexp(double(sample) * weight, -fractional) + .5));
}

void hierarchy(unsigned a, unsigned b) {
    const auto baseline = decode(xxch({.embedded = false}));
    const auto first = group(a, {55, 0x221, {119, 61, 125}}); // C, LFE, Lss
    const auto second = group(b, {41, 0x401 | a, {61, 125, 105}}); // C, first rear, Rss
    const auto full = decode(extension(first, second));
    const auto seven = decode(extension(group(a, {55, 0x201, {119, 125}}), second, true, false), false);
    const std::vector<SpeakerRole> no_sub{front_left, front_right, centre, side_left, side_right, rear_left, rear_right};
    CHECK(baseline && full && full.speakers == baseline.speakers && full.frames == 512);
    CHECK(seven && seven.speakers == no_sub && seven.frames == 512 && seven.channels == 7);

    // D.11 indices 216 and 160 give Q16 inverse scales 92682 and
    // 207243. The second scale times the two signs of unity rounds to
    // +103622 and -103621 in Q15. Undo A before separating B from A.
    for (unsigned i = 0; i < 512; ++i) {
        const auto raw = [&](unsigned ch) { return q23(baseline, i, ch); };
        const int first_rear = raw(a == left ? 6 : 7), second_rear = raw(b == left ? 6 : 7);
        const auto core1 = [&](unsigned ch) { return rounded(raw(ch), 92682, 16); };
        const auto outer = [](int x) { return rounded(x, 207243, 16); };
        const int restored = outer(first_rear) - rounded(second_rear, 103622, 15);
        const int expected[]{
            outer(core1(0)), outer(core1(1)),
            outer(core1(2) - rounded(first_rear, 32767, 15)) - rounded(second_rear, -103621, 15),
            outer(core1(3) - rounded(first_rear, -46341, 15)),
            outer(core1(4) - rounded(first_rear, 46341, 15)), outer(core1(5)) - second_rear,
            a == left ? restored : second_rear, a == right ? restored : second_rear};
        for (unsigned ch = 0; ch < 8; ++ch) {
            CHECK(q23(full, i, ch) == expected[ch]);
            if (ch != 3) CHECK(q23(seven, i, ch - (ch > 3)) == expected[ch]);
        }
    }
}

void sample_clocks() {
    const auto compare = [](const Bytes& unit, unsigned factor) {
        const auto expected = CoreDecoder{CoreDecoder::Output::hra}.decode(unit);
        const auto got = CoreDecoder{CoreDecoder::Output::hra}.decode(clock_44100(unit));
        CHECK(expected && got && got.profile == DtsPcmProfile::hd_hra && !got.compatibility_fallback);
        CHECK(got.sample_rate == 44100 * factor && got.frames == 512 * factor);
        CHECK(got.speakers == expected.speakers && got.pcm == expected.pcm);
        return got;
    };
    // FFmpeg 9.1 +bitexact, 44.1 kHz stereo XBR, both channels in Q23.
    const auto stereo = compare(xbr(0), 1);
    CHECK(q23(stereo, 250, 0) == 859988 && q23(stereo, 250, 1) == 1417709);
    // Table E-2, constructions 3/5, 8/9 and 12/13.
    for (auto layer : {XxchLayer::none, XxchLayer::xbr, XxchLayer::x96}) {
        const auto factor = layer == XxchLayer::x96 ? 2u : 1u;
        compare(embedded_xxch(layer), factor);
        compare(packet(xxch(), true, layer), factor);
    }
}

void boundaries() {
    const auto a = group(left), b = group(right);
    const auto valid = extension(a, b);
    const auto missing = decode(extension(a));
    CHECK(!missing && missing.failure == DtsDecodeFailure::unsupported && missing.pcm.empty());
    for (const auto& bad : {extension(a, a), extension(b, b),
                            extension(group(left, {61, right, {125}}), b),
                            extension(a, group(right, {61, right, {125}})),
                            extension(a, group(right, {61, left, {126}})),
                            extension(a, group(right, {10, left, {125}})),
                            extension(a, b, true, true, -1), extension(a, b, true, true, 1)}) {
        const auto result = decode(bad);
        CHECK(!result && result.failure == DtsDecodeFailure::corrupt && result.pcm.empty());
    }
    const auto no_lfe = decode(extension(a, group(right, {61, 0x20, {125}}), true, false), false);
    CHECK(!no_lfe && no_lfe.failure == DtsDecodeFailure::corrupt && no_lfe.pcm.empty());

    const auto header = (valid[4] >> 2) + 1u;
    // Corrupt frame CRC, set CRCs, and final DSYNC in each bounded payload.
    for (const auto offset : {header - 1, header + (a[0] >> 1), header + unsigned(a.size()) + (b[0] >> 1),
                              header + unsigned(a.size()) - 1, unsigned(valid.size()) - 1}) {
        auto damaged = valid;
        damaged[offset] ^= 0x80;
        CoreDecoder reader{CoreDecoder::Output::hra};
        const auto result = reader.decode(packet(damaged));
        // The ExSS component parser checks the XXCH frame header before
        // sending the individual groups to the audio decoder.
        const auto cause = offset == header - 1 ? DtsDecodeFailure::framing : DtsDecodeFailure::corrupt;
        CHECK(!result && result.failure == cause && result.pcm.empty());
        CHECK(!reader.decode(packet(valid)));
        reader.reset();
        CHECK(reader.decode(packet(valid)).pcm == decode(xxch({.embedded = false})).pcm);
    }
}
} // namespace

int main() {
    packing();
    sample_clocks();
    hierarchy(left, right);
    hierarchy(right, left);
    boundaries();
    return 0;
}
