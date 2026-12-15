// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/xll_bed.hpp"
#include "fixtures/dts_audio.hpp"
#include "fixtures/dts_mode1.hpp"

#include <ooa/dts_decoder.hpp>

#include <initializer_list>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using enum SpeakerRole;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct Plane {
    SpeakerRole role;
    unsigned coded;
};

// Match each playback role to its independently coded ramp, including
// the boundary between the two 256-sample segments.
void verify(const DtsPcmResult& frame, std::initializer_list<Plane> planes, unsigned bits,
            bool reverse = false) {
    CHECK(frame && !frame.compatibility_fallback && !frame.standard_heights);
    CHECK(frame.objects.empty() && frame.hd_fold == DtsHdFold::none);
    CHECK(frame.sample_rate == 48000 && frame.frames == 512);
    CHECK(frame.channels == planes.size() && frame.speakers.size() == planes.size());
    CHECK(frame.pcm.size() == 512 * planes.size());
    unsigned dest = 0;
    for (auto [role, coded] : planes) {
        CHECK(frame.speakers[dest] == role);
        for (unsigned i = 0; i < 512; ++i) {
            const unsigned t = reverse ? 511 - i : i;
            const auto magnitude = static_cast<int>((coded + 1) * 1301 + t);
            const int expected = t % 2 ? -magnitude : magnitude;
            CHECK(static_cast<double>(frame.pcm[i * frame.channels + dest]) * (1u << (bits - 1)) == expected);
        }
        ++dest;
    }
}

void single_sets() {
    for (unsigned bits : {16u, 24u}) {
        const auto check = [&](std::initializer_list<Plane> planes) {
            const auto au = exss(static_cast<unsigned>(planes.size()), bits);
            const auto decoded = dts::XllBedDecoder{}.decode(au);
            verify(decoded, planes, bits);
#ifdef OOA_TEST_DCA
            const auto reference = DtsDecoder(DtsPresentation::compatibility_bed).decode(au);
            CHECK(reference && reference.speakers == decoded.speakers && reference.pcm == decoded.pcm);
#endif
        };
        check({{centre, 0}});
        check({{front_left, 0}, {front_right, 1}});
        check({{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 5},
               {surround_left, 3}, {surround_right, 4}});
        check({{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3},
               {side_left, 6}, {side_right, 7}, {rear_left, 4}, {rear_right, 5}});
    }
}

void direct_sets() {
    for (unsigned bits : {16u, 24u}) {
        Bytes body;
        append_sets(body, {{6, 0, 0x627}, {2, 6, 0x180}}, bits);
        const auto payload = xll_frame(body, 2);
        const auto au = wrap_xll(payload, 8, bits);
        const auto bed = dts::XllBedDecoder{}.decode(au);
        verify(bed, {{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3},
                     {side_left, 4}, {side_right, 5}, {rear_left, 6}, {rear_right, 7}}, bits);
#ifdef OOA_TEST_DCA
        CHECK(DtsDecoder{}.decode(au).pcm == bed.pcm);
#endif
        CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(payload, 8, bits, false, true, 1024)));
        CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(payload, 6, bits)));
        if (bits == 24) CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(payload, 8, 16)));
    }
    for (unsigned mask : {0x003u, 0x020u, 0x180u}) {
        Bytes body;
        // 2 channels in ExSS. Reject a partial pair, a missing signal
        // and the correct count assigned to the wrong speaker group.
        append_sets(body, {{2, 0, mask}}, 24);
        CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(xll_frame(body, 1), 2, 24)));
    }
}

void mixed_precision() {
    Bytes body;
    append_sets(body, {{6, 0, 0x627, false, 20}, {2, 6, 0x180, false, 16}}, 24);
    const auto bed = dts::XllBedDecoder{}.decode(wrap_xll(xll_frame(body, 2), 8, 20));
    CHECK(bed && bed.channels == 8 && bed.frames == 512);
    // The side and rear signals occupy the same storage width but have
    // different zero-dB references, even at the first sample of segment 2.
    for (unsigned i = 0; i < bed.frames; ++i) {
        CHECK(bed.pcm[8 * i + 4] == sample(4, i) * 0x1p-19);
        CHECK(bed.pcm[8 * i + 6] == sample(6, i) * 0x1p-15);
    }
}

void d4_bed() {
    // The first set carries the sides. The second carries just the rears.
    const std::initializer_list<Plane> planes{
        {front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3},
        {side_left, 4}, {side_right, 5}, {rear_left, 6}, {rear_right, 7}};
    const auto first = mode1::packet(mode1::tail(5, 0, 58, mode1::Mapping::mixed));
    const auto backwards = [](unsigned c, unsigned i) { return sample(c, 511 - i); };
    const auto next = mode1::packet(mode1::tail(5, 1, 58, mode1::Mapping::mixed), false, backwards, false, false);
    dts::XllBedDecoder reader;
    const auto a = reader.decode(first);
    const auto b = reader.decode(next);
    verify(a, planes, 24);
    verify(b, planes, 24, true);
#ifdef OOA_TEST_DCA
    DtsDecoder reference(DtsPresentation::compatibility_bed);
    CHECK(reference.decode(first).pcm == a.pcm);
    CHECK(reference.decode(next).pcm == b.pcm);
#endif
    reader.reset();
    const auto missing = reader.decode(next);
    CHECK(!missing && missing.pcm.empty() && missing.speakers.empty());
    reader.reset();
    CHECK(reader.decode(first).pcm == a.pcm);
}

void hierarchical_mix() {
    const auto decode = [](std::initializer_list<Set> sets, unsigned channels) {
        Bytes body;
        append_sets(body, sets, 24);
        const auto packet = wrap_xll(xll_frame(body, static_cast<unsigned>(sets.size())), channels, 24);
        return dts::XllBedDecoder{}.decode(packet);
    };
    // A transmitted primary Lo/Ro matrix does not alter the full mix.
    unsigned stereo[]{256, 497, 256, 473, 256, 256, 256, 256, 497, 256, 473, 256};
    verify(decode({{6, 0, 0x03f, false, 0, stereo}}, 6),
           {{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 5},
            {surround_left, 3}, {surround_right, 4}}, 24);
    stereo[0] = 511;
    CHECK(!decode({{6, 0, 0x03f, false, 0, stereo}}, 6));

    // Original order: L R | C LFE Lss Rss | Lsr Rsr. The first matrix
    // is evaluated before the second one removes the folded rear feeds.
    const auto layers = [&](unsigned scale, unsigned coefficient) {
        const unsigned inner[]{scale, 256, 256, coefficient, 256, scale, 256, 256, 256, coefficient};
        const unsigned outer[]{473, 256, 256, 473, 256, 256, 473, 256, 256,
                               473, 256, 256, 473, 217, 256, 473, 256, 217};
        return decode({{2, 0, 0x006}, {4, 2, 0x621, false, 0, inner}, {2, 6, 0x180, false, 0, outer}}, 8);
    };
    const auto scene = layers(101, 217);
    CHECK(scene && scene.channels == 8);
    const auto contribution = [](int signal, int gain) {
        return static_cast<int>((std::int64_t{signal} * gain + 16384) >> 15);
    };
    for (unsigned i = 0; i < 512; ++i) {
        for (unsigned side = 0; side < 2; ++side) {
            const auto input = sample(4 + side, i);
            CHECK(scene.pcm[8*i + side] * 0x1p23 == sample(side, i) - contribution(input, -231696));
            CHECK(scene.pcm[8*i + 4 + side] * 0x1p23 == input - contribution(sample(6 + side, i), -32767));
        }
    }
    CHECK(!layers(40, 217)); // Below the -40 dB scale floor.
    CHECK(!layers(101, 242)); // Reserved coefficient.

    // At the exact half-step the magnitude rounds up before the sign is applied.
    const unsigned half[]{95, 241, 0, 0, 0, 497, 0, 0, 0, 0};
    const auto pair = decode({{2, 0, 6}, {4, 2, 0x039, false, 0, half}}, 6);
    CHECK(pair);
    for (unsigned i = 0; i < 512; ++i)
        CHECK(pair.pcm[6*i] * 0x1p23 == sample(0, i) - contribution(sample(2, i), -389449));
    const auto direct = decode({{2, 0, 6}, {4, 2, 0x039, false, 0, half, false}}, 6);
    verify(direct, {{front_left, 0}, {front_right, 1}, {centre, 2}, {lfe, 5},
                    {surround_left, 3}, {surround_right, 4}}, 24);
    const auto reduced = decode({{2, 0, 6, false, 20}, {4, 2, 0x039, false, 20, half}}, 6);
    CHECK(reduced);
    for (unsigned i = 0; i < pair.pcm.size(); ++i) CHECK(reduced.pcm[i] == pair.pcm[i] * 16);
    const auto mismatched = decode({{2, 0, 6, false, 20}, {4, 2, 0x039, false, 16, half}}, 6);
    CHECK(!mismatched && mismatched.failure == DtsDecodeFailure::unsupported);
    const unsigned invalid[]{511, 0, 0, 0, 0, 497, 0, 0, 0, 0};
    CHECK(!decode({{2, 0, 6}, {4, 2, 0x039, false, 0, invalid, false}}, 6));
}

void core_residuals() {
    for (bool small : {true, false}) {
        const auto tail = small ? mode1::tail(1, 0, 58, mode1::Mapping::five_one)
                                : mode1::tail(5, 0, 58, mode1::Mapping::mixed);
        dts::XllBedDecoder reader;
        CHECK(reader.decode(mode1::packet(tail, false, sample, small)));
        const auto rejected = reader.decode(mode1::packet(tail, true, sample, small));
        CHECK(!rejected && rejected.failure == DtsDecodeFailure::unsupported);
        CHECK(rejected.pcm.empty() && rejected.speakers.empty() && rejected.objects.empty());
    }
}
} // namespace

int main() {
    single_sets();
    direct_sets();
    mixed_precision();
    d4_bed();
    hierarchical_mix();
    core_residuals();
}
