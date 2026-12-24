// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_decoder.hpp>
#include <ooa/dts_access_unit.hpp>

#include "fixtures/dts_audio.hpp"
#include "fixtures/dts_mode1.hpp"
#include "fixtures/dts_xll_standalone.hpp"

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
    // A stream change schedules exactly one compatible Core interval.
    const auto next = pbr::packet(core(), xll(8, 24, Heights::none), {.id=1});
    const auto transition = decoder.decode(next);
    DtsDecoder reference;
    CHECK(reference.preroll(core()));
    CHECK(reference.preroll(core()));
    CHECK(transition.compatibility_fallback && transition.profile == Profile::core);
    CHECK(transition.speakers == stereo && transition.pcm == reference.decode(core()).pcm);
    verify_xll(decoder.decode(next), 8, 24);
}

void standalone_switch() {
    const auto units = standalone::switched();
    DtsDecoder reader;
    const auto start = reader.decode(units[0]);
    const auto gap = reader.decode(units[1]);
    const auto ramp = reader.decode(units[2]);
    const auto resumed = reader.decode(units[3]);
    reader.reset();
    CHECK(start && !start.xll_muted && !start.xll_fade_in);
    CHECK(gap && gap.xll_muted && !gap.xll_fade_in && !gap.compatibility_fallback);
    CHECK(gap.pcm.size() == 8 * 512 && std::ranges::all_of(gap.pcm, [](float x) { return x == 0; }));
    CHECK(ramp && !ramp.xll_muted && ramp.xll_fade_in);
    CHECK(resumed && !resumed.xll_muted && !resumed.xll_fade_in);
    for (unsigned i = 0; i < 512; ++i) {
        const float sign = i % 2 ? -1.f : 1.f;
        CHECK(ramp.pcm[i * 8] == sign * (20000 + 2602 + i) * 0x1p-23f * (i / 511.f));
        CHECK(resumed.pcm[i * 8] == sign * (30000 + 2602 + i) * 0x1p-23f);
    }
    CHECK(reader.preroll(units[0]));
    const auto primed = reader.preroll(units[1]);
    CHECK(!primed && primed.error.empty());
    CHECK(reader.decode(units[2]).pcm == ramp.pcm);
}

void reject(Bytes input) {
    DtsDecoder decoder;
    const auto result = decoder.decode(input);
    CHECK(!result && !result.error.empty() && result.pcm.empty() && result.speakers.empty());
    CHECK(!decoder.decode(core()));
    decoder.reset();
    verify_core(decoder.decode(core()), false);
}

Bytes fixed_presentation(Heights mode, bool static_fields = true, HeightCoding coding = {}) {
    auto result = core(192, true);
    const auto extension = exss(8, 24, true, true, 512, static_fields, mode, coding);
    result.insert(result.end(), extension.begin(), extension.end());
    return result;
}

void verify_heights(const DtsPcmResult& full, const DtsPcmResult& folded, unsigned precision) {
    CHECK(full && full.standard_heights && full.profile == Profile::hd_ma_x && !full.compatibility_fallback);
    CHECK(folded && !folded.standard_heights && folded.profile == Profile::hd_ma_x && !folded.compatibility_fallback);
    CHECK(full.sample_rate == 48000 && full.frames == 512 && full.channels == 12);
    CHECK(folded.sample_rate == 48000 && folded.frames == 512 && folded.channels == 8);
    CHECK(full.speakers == seven_one_four && full.pcm.size() == 512 * 12);
    CHECK(folded.speakers == seven_one && folded.pcm.size() == 512 * 8);
    constexpr unsigned coded[]{1, 2, 0, 3, 4, 5, 6, 7};
    constexpr unsigned paired[]{0, 1, 6, 7};
    for (unsigned i = 0; i < 512; ++i) {
        double expected[8];
        for (unsigned ch = 0; ch < 8; ++ch) {
            expected[ch] = sample(coded[ch], i);
            CHECK(folded.pcm[8 * i + ch] * 0x1p23 == expected[ch]);
        }
        for (unsigned plane = 0; plane < 4; ++plane) {
            const auto height = double(sample(8 + plane, i)) / (1U << (precision - 1));
            CHECK(full.pcm[12 * i + 8 + plane] == height);
            // Round the fold in 24-bit bed units. At 20 bits, TFL[67] and
            // TBR[260] hit exact negative and positive half-unit ties.
            expected[paired[plane]] -= std::floor(height * 0x1p23 * (23170.0 / 32768) + 0.5);
        }
        for (unsigned ch = 0; ch < 8; ++ch)
            CHECK(full.pcm[12 * i + ch] * 0x1p23 == expected[ch]);
    }
}

void height_precision() {
    constexpr HeightCoding variants[]{{16}, {18}, {20}, {20, 4}};
    for (const auto coding : variants) {
        const auto input = fixed_presentation(Heights::original, true, coding);
        DtsDecoder automatic, bed(DtsPresentation::compatibility_bed);
        verify_heights(automatic.decode(input), bed.decode(input), coding.precision);
    }
}

void heights() {
    const auto first = fixed_presentation(Heights::original);
    const auto residual = fixed_presentation(Heights::residual_bed);
    DtsDecoder automatic, bed(DtsPresentation::compatibility_bed);
    const auto full = automatic.decode(first);
    const auto folded = bed.decode(first);
    verify_heights(full, folded, 24);
    const auto continued = fixed_presentation(Heights::original, false);
    CHECK(automatic.decode(continued).pcm == full.pcm);
    reject(continued);
    const auto continuous = automatic.decode(residual);
    CHECK(continuous.standard_heights && !continuous.compatibility_fallback);
    CHECK(!automatic.decode(fixed_presentation(Heights::none)));

    // The first set carries a centre residual. The cold bank starts from
    // zero history and the other eleven signals are independently coded.
    bed.reset();
    automatic.reset();
    const auto reference = DtsDecoder{}.decode(core(192, true));
    const auto cold = automatic.decode(residual);
    const auto cold_bed = bed.decode(residual);
    CHECK(reference.speakers == five_one && reference.frames == 512);
    CHECK(cold.speakers == seven_one_four && cold.standard_heights && !cold.compatibility_fallback);
    CHECK(cold_bed.speakers == seven_one && !cold_bed.standard_heights && !cold_bed.compatibility_fallback);
    CHECK(cold.profile == Profile::hd_ma_x && cold_bed.profile == Profile::hd_ma_x);
    for (unsigned i = 0; i < 512; ++i) {
        for (unsigned c = 0; c < 12; ++c) {
            const float correction = c == 2 ? reference.pcm[i * 6 + 2] : 0.f;
            CHECK(cold.pcm[i * 12 + c] == full.pcm[i * 12 + c] + correction);
            if (c < 8) CHECK(cold_bed.pcm[i * 8 + c] == folded.pcm[i * 8 + c] + correction);
        }
    }
    CHECK(cold.pcm != continuous.pcm && automatic.decode(residual).pcm == continuous.pcm);
    CHECK(bed.decode(residual).pcm != cold_bed.pcm);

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

// AU 0 carries its entire XLL and the start of AU 1. A continuation
// delivers the second frame without a sync word of its own.
void prefetched_layers() {
    using enum DtsPresentation;
    for (auto mode : {automatic, hd_mode1_v1, hd_objects_v1, hd_expanded_sources}) {
        const auto ordinary = [mode](unsigned i) {
            if (mode == automatic)
                return fixed_presentation(Heights::original, true, i ? HeightCoding{20, 4} : HeightCoding{});
            const auto map = mode == hd_mode1_v1 ? mode1::Mapping::rows : mode1::Mapping::position;
            return mode1::packet(mode1::tail(2, i, 58, map));
        };
        const auto first = ordinary(0), second = ordinary(1);
        auto head = pbr::payload(first);
        auto tail = pbr::payload(second);
        Bytes together(head.begin(), head.end());
        together.insert(together.end(), tail.begin(), tail.begin() + 12);
        const auto start = pbr::packet(pbr::carrier(first), together);
        const auto end = pbr::packet(pbr::carrier(second), tail.subspan(12), {.static_fields=false, .sync=false});
        DtsDecoder direct(mode), buffered(mode);
        const auto a = direct.decode(first), b = direct.decode(second);
        CHECK(a && b && a.pcm != b.pcm);
        CHECK(buffered.decode(start).pcm == a.pcm);
        const auto result = buffered.decode(end);
        CHECK(result && result.standard_heights && result.pcm == b.pcm && result.speakers == b.speakers);
        CHECK(result.objects.size() == b.objects.size() && result.hd_fold == b.hd_fold);
        for (unsigned j = 0; j < b.objects.size(); ++j) {
            CHECK(result.objects[j].pcm == b.objects[j].pcm);
            CHECK(result.objects[j].azimuth_degrees == b.objects[j].azimuth_degrees);
        }
        buffered.reset();
        CHECK(buffered.preroll(start));
        CHECK(buffered.decode(end).pcm == b.pcm);
        const auto switched = buffered.decode(pbr::packet(pbr::carrier(first), head, {.id=1}));
        CHECK(!switched && switched.failure == DtsDecodeFailure::unsupported_heights);
    }
}

void delayed_objects() {
    const auto packet = mode1::packet(mode1::tail(2, 0));
    const auto payload = pbr::payload(packet), carrier = pbr::carrier(packet);
    const auto lead = pbr::packet(carrier, payload.first(12), {.delay=1});
    const auto due = pbr::packet(carrier, payload.subspan(12), {.sync=false});
    DtsDecoder objects(DtsPresentation::hd_objects_v1);
    const auto incomplete = objects.decode(lead);
    CHECK(!incomplete && incomplete.failure == DtsDecodeFailure::unsupported_heights);
    CHECK(incomplete.pcm.empty() && incomplete.objects.empty());

    objects.reset();
    CHECK(objects.preroll(lead).compatibility_fallback);
    const auto actual = objects.decode(due);
    const auto expected = DtsDecoder{DtsPresentation::hd_objects_v1}.decode(packet);
    CHECK(actual && actual.pcm == expected.pcm && !actual.compatibility_fallback);
    CHECK(actual.objects.size() == 2 && expected.objects.size() == 2);
    for (unsigned i = 0; i < 2; ++i) CHECK(actual.objects[i].pcm == expected.objects[i].pcm);
}

void delayed_heights() {
    const auto initial = fixed_presentation(Heights::original);
    const auto residual = fixed_presentation(Heights::residual_bed);
    const auto payload = pbr::payload(residual);
    const auto carrier = pbr::carrier(initial);
    // Cold entry in the preceding frame's tail. The next XLL needs
    // the fixed-point Core history from this preroll AU.
    Bytes prefix(16);
    prefix.insert(prefix.end(), payload.begin(), payload.begin() + 12);
    const auto lead = pbr::packet(carrier, prefix, {.delay=1, .offset=16});
    const auto continuation = pbr::packet(carrier, payload.subspan(12), {.sync=false});
    DtsDecoder direct, buffered;
    CHECK(direct.decode(initial));
    const auto expected = direct.decode(residual);
    const auto warm = buffered.preroll(lead);
    CHECK(warm && warm.compatibility_fallback && !warm.standard_heights);
    const auto actual = buffered.decode(continuation);
    CHECK(expected && actual && actual.standard_heights && actual.pcm == expected.pcm);

    buffered.reset();
    CHECK(buffered.preroll(lead));
    auto bad = continuation;
    const auto unit = inspect_dts_access_unit(residual, true);
    const auto& asset = unit.asset();
    const auto offset = asset.xll.aligned_tail_offset - asset.components[0].byte_offset;
    bad.at(bad.size() - payload.size() + offset + 19) ^= 1;
    const auto damaged = buffered.decode(bad);
    CHECK(!damaged && damaged.failure == DtsDecodeFailure::heights && damaged.error_offset == 0);

    // A complete XLL can arrive early. Its bed and height extension
    // share one due time, even when the next packet has its own sync.
    buffered.reset();
    const auto early = pbr::packet(carrier, pbr::payload(initial), {.delay=1});
    const auto prime = buffered.preroll(early);
    CHECK(prime && prime.compatibility_fallback && prime.speakers == five_one);
    const auto first = DtsDecoder{}.decode(initial);
    CHECK(first.standard_heights && buffered.decode(pbr::packet(carrier, payload)).pcm == first.pcm);
    CHECK(first.pcm != expected.pcm);

    // The declared sync points past another complete frame. Start both
    // the bed and the extension at that offset, even on a cold seek.
    auto pair = xll(8, 24, Heights::residual_bed);
    const auto second_sync = static_cast<unsigned>(pair.size());
    const auto different = xll(8, 24, Heights::original, {20, 4});
    pair.insert(pair.end(), different.begin(), different.end());
    const auto indexed = pbr::packet(carrier, pair, {.offset=second_sync});
    buffered.reset();
    const auto selected = buffered.decode(indexed);
    CHECK(selected.standard_heights && selected.pcm != first.pcm);
    verify_heights(selected, DtsDecoder(DtsPresentation::compatibility_bed).decode(indexed), 20);
}

void bed_preroll() {
    const auto carrier = core(192, true);
    const auto plain = xll(8, 24, Heights::none);
    const auto tail = pbr::packet(carrier, pbr::View(plain).subspan(12), {.sync=false});
    // Keep the prefetched header across two ordinary MA preroll AUs.
    auto both = plain;
    both.insert(both.end(), plain.begin(), plain.begin() + 12);
    DtsDecoder reader;
    verify_xll(reader.preroll(pbr::packet(carrier, both)), 8, 24);
    verify_xll(reader.preroll(tail), 8, 24);
    verify_xll(reader.decode(pbr::packet(carrier, plain)), 8, 24);

    // With an initially incomplete XLL, acquire the presentation on
    // the continuation. Only spatial references bind the stream ID.
    for (auto mode : {Heights::none, Heights::original}) {
        reader.reset();
        const auto data = xll(8, 24, mode);
        Bytes lead(16);
        lead.insert(lead.end(), data.begin(), data.begin() + 12);
        CHECK(reader.preroll(pbr::packet(carrier, lead, {.delay=1, .offset=16})));
        const auto first = reader.decode(pbr::packet(carrier, pbr::View(data).subspan(12), {.sync=false}));
        CHECK(first && first.standard_heights == (mode == Heights::original));
        const auto switched = reader.decode(pbr::packet(carrier, data, {.id=1}));
        if (mode == Heights::none) {
            CHECK(switched && switched.compatibility_fallback && switched.speakers == five_one);
            verify_xll(reader.decode(pbr::packet(carrier, data, {.id=1})), 8, 24);
        } else CHECK(!switched && switched.failure == DtsDecodeFailure::unsupported_heights);
    }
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
    standalone_switch();
    heights();
    height_precision();
    prefetched_layers();
    delayed_objects();
    delayed_heights();
    bed_preroll();
    failures();
}
