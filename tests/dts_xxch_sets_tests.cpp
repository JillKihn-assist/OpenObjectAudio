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

void speaker_masks() {
    // The same primary signals may represent LS/RS or Lss/Rss. Replace
    // the matrix destinations as well, preserving every decoded sample.
    const auto sides = xxch_core(xxch());
    const auto surrounds = xxch_core(xxch({.left = 8, .right = 16}, 0x3f));
    CoreDecoder reader{CoreDecoder::Output::hra};
    const auto original = reader.decode(sides);
    CHECK(original && original.speakers[4] == side_left && original.speakers[5] == side_right);
    const auto changed = reader.decode(surrounds);
    CHECK(!changed && changed.pcm.empty() && changed.failure == DtsDecodeFailure::unsupported);
    reader.reset();
    const auto remapped = reader.decode(surrounds);
    CHECK(remapped && remapped.pcm == original.pcm);
    CHECK(remapped.speakers[4] == surround_left && remapped.speakers[5] == surround_right);
    CHECK(CoreDecoder{}.decode(sides).pcm == CoreDecoder{}.decode(surrounds).pcm);

    // A single Cs has its own XXCH matrix. PCMR.ES alone must not
    // trigger a second implicit equal-power fold. Send distinct signs
    // to LFE (last synthesis plane) and Rss, leaving Lss unchanged.
    auto cs = xxch_core(extension(group(0x40, {61, 0x420, {125, 61}})));
    cs[12] |= 0x40;
    const auto six = CoreDecoder{CoreDecoder::Output::hra}.decode(cs);
    const auto plain = CoreDecoder{CoreDecoder::Output::hra}.decode(xxch_core(xxch({.embedded = false})));
    const std::vector<SpeakerRole> order{front_left, front_right, centre, lfe, back_centre, side_left, side_right};
    CHECK(plain && six && six.speakers == order && six.frames == 512 && six.channels == 7);
    CHECK(six.profile == DtsPcmProfile::hd_hra && !six.compatibility_fallback);
    for (unsigned i = 0; i < six.frames; ++i) {
        const int centre_feed = q23(plain, i, 6);
        for (unsigned c = 0; c < 3; ++c) CHECK(q23(six, i, c) == q23(plain, i, c));
        CHECK(q23(six, i, 3) == q23(plain, i, 3) - centre_feed);
        CHECK(q23(six, i, 4) == centre_feed);
        CHECK(q23(six, i, 5) == q23(plain, i, 4));
        CHECK(q23(six, i, 6) == q23(plain, i, 5) + centre_feed);
    }
    // The fixture's ExSS directory still advertises the eight-channel bed.
    CHECK(!decode(extension(group(0x40))));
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

void joint_x96() {
    using dts::core::JointCoding;
    using enum JointCoding;
    const auto bytes = core(192, true);
    const auto frame = probe_dts_frame(bytes, true).frame;
    const auto pair = xxch({.embedded = false});
    const auto split = extension(group(left), group(right));
    const auto reversed = extension(group(right), group(left));
    constexpr X96Band rss{5}, lsr{1}, rsr{-1}, join{.join = 1};
    const auto bands = [&](const Bytes& low, const Bytes& high, JointCoding coding = automatic) {
        return dts::CoreSubbands{coding}.decode(frame, dts::CoreExtension::x96, {.x96 = high, .xxch = low}).x96;
    };
    // Distinct positions and signs in both subframes. A reference with
    // all channels independently coded must reconstruct the same blocks.
    const auto direct = bands(pair, xxch_x96(false, rss, lsr, rsr));
    CHECK(direct.size() == 7);
    for (unsigned i = 0; i < 16; ++i) {
        const int pulse = i < 8 ? 144544 : -144544;
        CHECK(direct[4][i][32] == (i % 8 == 1 ? pulse : 0));
        CHECK(direct[5][i][32] == (i % 8 == 0 ? pulse : 0));
        CHECK(direct[6][i][32] == (i % 8 == 0 ? -pulse : 0));
    }
    const auto reference = [&](X96Band side, X96Band l, X96Band r) {
        return bands(pair, xxch_x96(false, side, l, r));
    };
    // Table 6-9. A set-local index of 1 selects Lsr. When Rss ends
    // at band 31, that is the only source of band 32.
    const auto both = xxch_x96(false, rss, lsr, join);
    const auto previous = xxch_x96(false, rss, {}, join);
    const auto only_local = xxch_x96(false, {}, lsr, join);
    const auto second = xxch_x96(false, rss, lsr, {.join = 2});
    CHECK(bands(pair, both, local) == reference(rss, lsr, lsr));
    CHECK(bands(pair, only_local) == reference({}, lsr, lsr));
    CHECK(bands(pair, second) == reference(rss, lsr, lsr));
    // FFmpeg 9.1 +bitexact. In a 5+2 partition index 1 copies Rss
    // even when Lsr carries the same number of bands.
    CHECK(bands(pair, both, dca) == reference(rss, lsr, rss));
    CHECK(bands(pair, previous, dca) == reference(rss, {}, rss));
    CHECK(bands(pair, xxch_x96(false, rss, join, rsr), dca) == reference(rss, rss, rsr));
    CHECK(bands(pair, second, dca) == reference(rss, lsr, lsr));

    // 5+1+1. The previous set follows transmission order. Only the
    // combined low-band pair is supported by the external reference.
    for (const auto* low : {&pair, &split}) {
        CHECK(bands(*low, xxch_x96(true, rss, join, rsr), dca) == reference(rss, rss, rsr));
        CHECK(bands(*low, xxch_x96(true, rss, lsr, join), dca) == reference(rss, lsr, lsr));
        CHECK(bands(*low, xxch_x96(true, {}, lsr, join), dca) == reference({}, lsr, lsr));
    }
    CHECK(bands(reversed, xxch_x96(true, rss, join, lsr), dca) == reference(rss, lsr, rss));
    CHECK(bands(reversed, xxch_x96(true, rss, rsr, join), dca) == reference(rss, rsr, rsr));

    const auto reject = [&](const Bytes& high, JointCoding coding, bool unsupported = false) {
        try {
            bands(pair, high, coding);
        } catch (std::string_view error) {
            CHECK(error.starts_with(unsupported ? "unsupported_" : "invalid_"));
            return;
        }
        throw std::runtime_error("invalid X96 joint source accepted");
    };
    reject(both, automatic, true);
    reject(previous, automatic, true);
    reject(previous, local);
    reject(second, local);
    reject(only_local, dca);
    reject(xxch_x96(false, {}, join, rsr), local); // Later channel only.
    reject(xxch_x96(true, rss, {}, join), dca); // Cannot skip the preceding mono set.
    reject(xxch_x96(true, rss, join, join), dca); // A copied band cannot extend the source range.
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
    speaker_masks();
    sample_clocks();
    joint_x96();
    hierarchy(left, right);
    hierarchy(right, left);
    boundaries();
    return 0;
}
