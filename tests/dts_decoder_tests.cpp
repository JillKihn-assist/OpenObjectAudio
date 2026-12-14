// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_decoder.hpp>
#include <ooa/dts_access_unit.hpp>

#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using Role = SpeakerRole;
using Profile = DtsPcmProfile;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

const std::vector stereo{Role::front_left, Role::front_right};
const std::vector five_one{Role::front_left, Role::front_right, Role::centre, Role::lfe,
                           Role::surround_left, Role::surround_right};
const std::vector seven_one{Role::front_left, Role::front_right, Role::centre, Role::lfe,
                            Role::side_left, Role::side_right, Role::rear_left, Role::rear_right};
const std::vector seven_one_four{
    Role::front_left, Role::front_right, Role::centre, Role::lfe,
    Role::side_left, Role::side_right, Role::rear_left, Role::rear_right,
    Role::top_front_left, Role::top_front_right, Role::top_rear_left, Role::top_rear_right};

Bytes joined(Bytes extension) {
    auto result = core();
    result.insert(result.end(), extension.begin(), extension.end());
    return result;
}

void verify_core(const DtsPcmResult& decoded, bool surround) {
    CHECK(decoded && decoded.profile == Profile::core);
    CHECK(decoded.frames == 512 && decoded.sample_rate == 48000);
    CHECK(decoded.speakers == (surround ? five_one : stereo));
    CHECK(decoded.pcm.size() == 512 * decoded.speakers.size());
    // Identical subband waveforms, amplitude proportional to the coded
    // channel number. The LFE has its own independently coded signal.
    float peak = 0, lfe = 0;
    for (unsigned i = 0; i < 512; ++i) {
        const auto* p = decoded.pcm.data() + i * decoded.channels;
        const float ref = p[surround ? 2 : 0];
        peak = std::max(peak, std::abs(ref));
        if (surround) {
            CHECK(std::abs(2 * ref - p[0]) < 0.00001f && std::abs(3 * ref - p[1]) < 0.00001f);
            CHECK(std::abs(4 * ref - p[4]) < 0.00001f && std::abs(5 * ref - p[5]) < 0.00001f);
            lfe = std::max(lfe, std::abs(p[3]));
        } else {
            CHECK(std::abs(2 * ref - p[1]) < 0.00001f);
        }
    }
    CHECK(peak > 0.1f && peak < 0.2f);
    if (surround) CHECK(lfe > 0.001f && lfe < 0.01f);
}

void history() {
    DtsDecoder decoder;
    auto bytes = core();
    const auto first = decoder.decode(bytes);
    const auto second = decoder.decode(bytes);
    verify_core(first, false);
    CHECK(!first.compatibility_fallback && second && second.pcm != first.pcm);
    decoder.reset();
    for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
    CHECK(decoder.decode(bytes).pcm == first.pcm);
    decoder.reset();
    verify_core(decoder.decode(core(192, true)), true);
}

void verify_xll(const DtsPcmResult& decoded, unsigned channels, unsigned bits) {
    CHECK(decoded && decoded.profile == Profile::hd_ma && !decoded.compatibility_fallback);
    CHECK(decoded.sample_rate == 48000 && decoded.frames == 512 && decoded.channels == channels);
    CHECK(decoded.speakers == (channels == 8 ? seven_one : stereo));
    CHECK(decoded.pcm.size() == 512 * channels);
    constexpr unsigned coded[]{1, 2, 0, 3, 6, 7, 4, 5};
    for (unsigned i = 0; i < 512; ++i) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            const int expected = sample(channels == 8 ? coded[ch] : ch, i);
            CHECK(static_cast<double>(decoded.pcm[i * channels + ch]) * (1U << (bits - 1)) == expected);
        }
    }
}

void channel_presentations() {
    DtsDecoder decoder;
    verify_xll(decoder.decode(exss()), 2, 16);
    const auto without_static = exss(2, 16, false, true, 512, false);
    verify_xll(decoder.decode(without_static), 2, 16);
    decoder.reset();
    CHECK(!decoder.decode(without_static));
    decoder.reset();
    verify_xll(decoder.decode(exss(8, 24)), 8, 24);
    decoder.reset();
    // A fragment without a sync at startup has only the stereo Core.
    const auto fallback = decoder.decode(joined(exss(8, 24, true, false)));
    verify_core(fallback, false);
    CHECK(fallback.compatibility_fallback);
    verify_xll(decoder.decode(joined(exss(8, 24, true))), 8, 24);
}

void reject(Bytes input) {
    DtsDecoder decoder;
    const auto result = decoder.decode(input);
    CHECK(!result && !result.error.empty() && result.pcm.empty() && result.speakers.empty());
    CHECK(!decoder.decode(core()));
    decoder.reset();
    verify_core(decoder.decode(core()), false);
}

Bytes fixed_presentation(Heights mode, bool static_fields = true) {
    auto result = core(192, true);
    const auto extension = exss(8, 24, true, true, 512, static_fields, mode);
    result.insert(result.end(), extension.begin(), extension.end());
    return result;
}

void heights() {
    const auto first = fixed_presentation(Heights::original);
    const auto residual = fixed_presentation(Heights::residual_bed);
    DtsDecoder automatic, bed(DtsPresentation::compatibility_bed);
    const auto full = automatic.decode(first);
    const auto folded = bed.decode(first);
    CHECK(full && full.standard_heights && full.profile == Profile::hd_ma_x);
    CHECK(folded && !folded.standard_heights && folded.profile == Profile::hd_ma_x);
    CHECK(full.speakers == seven_one_four && full.pcm.size() == 512 * 12);
    CHECK(folded.speakers == seven_one && folded.pcm.size() == 512 * 8);
    constexpr unsigned coded[]{1, 2, 0, 3, 4, 5, 6, 7};
    // Height signals are folded at -3 dB into L/R and the rear pair.
    constexpr int height[]{8, 9, -1, -1, -1, -1, 10, 11};
    for (unsigned i = 0; i < 512; ++i) {
        for (unsigned ch = 0; ch < 8; ++ch) {
            int expected = sample(coded[ch], i);
            CHECK(folded.pcm[8 * i + ch] * 0x1p23 == expected);
            if (height[ch] >= 0)
                expected -= (sample(static_cast<unsigned>(height[ch]), i) * 23170 + 16384) >> 15;
            CHECK(full.pcm[12 * i + ch] * 0x1p23 == expected);
        }
        for (unsigned ch = 8; ch < 12; ++ch)
            CHECK(full.pcm[12 * i + ch] * 0x1p23 == sample(ch, i));
    }
    const auto continued = fixed_presentation(Heights::original, false);
    CHECK(automatic.decode(continued).pcm == full.pcm);
    reject(continued);
    CHECK(automatic.decode(residual).standard_heights);
    reject(residual); // A cold multi-set residual uses lossy Core recovery.
    bed.reset();
    const auto recovery = bed.decode(residual);
    CHECK(recovery.speakers == seven_one && recovery.compatibility_fallback);
    CHECK(recovery.profile == Profile::hd_ma_x && !recovery.standard_heights);
    const auto warmed = bed.decode(residual);
    CHECK(warmed && !warmed.compatibility_fallback && warmed.pcm != recovery.pcm);
    CHECK(!automatic.decode(fixed_presentation(Heights::none)));

    auto damaged = first;
    const auto unit = inspect_dts_access_unit(first, true);
    const auto offset = unit.exss_offset + unit.hd.assets[0].xll.aligned_tail_offset;
    damaged.at(offset + 19) ^= 1; // Envelope CRC, outside the XLL band payloads.
    reject(damaged);
    CHECK(bed.decode(damaged).pcm == folded.pcm);

    // Set the first coded L sample to -2^23, leaving a positive TFL contribution.
    const auto& xll = unit.hd.assets[0].xll;
    const auto band = unit.exss_offset + xll.navi_offset + xll.navi_bytes;
    auto clipped = first;
    const auto start = band * 8 + 12 + 256 * 24; // Linear coding parameters, then centre.
    for (auto bit = start; bit < start + 24; ++bit) clipped.at(bit / 8) |= 128U >> (bit % 8);
    reject(clipped);
    CHECK(bed.decode(clipped).pcm.at(0) == -1.f);
}

void failures() {
    reject({});
    reject(joined(core()));
    reject(exss(2, 16, true)); // Declares a required Core.
    reject(exss(2, 16, false, true, 1024)); // XLL has only 512 samples.
    auto truncated = joined(exss(2, 16, true));
    truncated.pop_back();
    reject(truncated);
    auto broken = core();
    broken[47] ^= 1; // DSYNC inside the first subframe.
    reject(broken);
    broken = core();
    broken[11] |= 0x40; // Incompatible VERNUM.
    reject(broken);
    auto damaged = joined(exss(2, 16, true));
    damaged[192 + 36 + 14 + 11] ^= 1; // XLL channel set CRC.
    reject(damaged);
}
} // namespace

int main() {
    history();
    channel_presentations();
    heights();
    failures();
}
