// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xch.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreDecoder;
using enum SpeakerRole;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

const std::vector<SpeakerRole> order{front_left, front_right, centre, lfe, surround_left, surround_right, back_centre};

int q23(const DtsPcmResult& pcm, unsigned frame, unsigned channel) {
    return static_cast<int>(pcm.pcm.at(frame * pcm.channels + channel) * 0x1p23f);
}

int contribution(int cs) {
    return static_cast<int>((std::int64_t{cs} * 23170 + 16384) >> 15);
}

void discrete() {
    CoreDecoder compatible, es{CoreDecoder::Output::es}, direct{CoreDecoder::Output::es};
    const auto tail = CoreDecoder(CoreDecoder::Output::es).decode(xch(0, {11, 3}));
    CHECK(tail && tail.frames == 355 && tail.speakers == order && tail.core_padding_samples == 3);
    // Q23 Cs samples measured with FFmpeg +bitexact, including filter history.
    constexpr int pulse[]{1789259, 377396, 212940};
    for (unsigned frame = 0; frame < 3; ++frame) {
        auto bytes = xch(frame);
        if (frame == 1) bytes[12] |= 0x10; // SUMS acts on Ls and Rs before removing Cs.
        const auto base = compatible.decode(bytes);
        const auto decoded = es.decode(bytes);
        CHECK(base && base.channels == 6);
        CHECK(decoded && decoded.profile == DtsPcmProfile::es && decoded.speakers == order);
        CHECK(decoded.frames == 512 && decoded.sample_rate == 48000 && decoded.channels == 7);
        if (!frame) CHECK(std::equal(tail.pcm.begin(), tail.pcm.begin() + 352 * 7, decoded.pcm.begin()));
        CHECK(q23(decoded, 250, 6) == pulse[frame]);
        bytes[12] ^= 0xc0; // Table 5-17: change PCMR from 5 to 6, clearing ES.
        const auto plain = direct.decode(bytes);
        CHECK(plain && plain.speakers == order);
        for (unsigned i = 0; i < decoded.frames; ++i) {
            const int cs = q23(decoded, i, 6);
            CHECK(q23(plain, i, 6) == cs);
            for (unsigned c = 0; c < 6; ++c) {
                const int input = q23(base, i, c);
                CHECK(q23(plain, i, c) == input);
                CHECK(q23(decoded, i, c) == input - (c >= 4 ? contribution(cs) : 0));
            }
        }
    }
}

// One subframe containing two groups. Only band 2 of Ls is coded.
// Cs obtains that band from the Core through JOINX with unity gain.
void joint() {
    auto bytes = xch(0);
    bytes[12] ^= 0xc0; // Direct surrounds
    std::fill(bytes.begin() + 13, bytes.end(), 0);
    Bits main;
    main.data.assign(bytes.begin(), bytes.begin() + 13);
    main.count = 104;
    main.put(4, 0); main.put(3, 4);
    for (unsigned i = 0; i < 5; ++i) main.put(5, 1);
    for (unsigned i = 0; i < 5; ++i) main.put(5, 2);
    main.put(25, 0);
    for (unsigned i = 0; i < 10; ++i) main.put(3, 6);
    for (unsigned i = 0; i < 5; ++i) main.put(24, 0xffffff);
    main.put(2, 1); main.put(18, 0);
    for (unsigned i = 0; i < 5; ++i) main.put(15, i == 3 ? 11 : 0);
    main.put(1, 0); main.put(7, 110);
    main.put(32, 0); main.put(32, 0); main.put(8, 90);
    for (unsigned i = 0; i < 16; ++i) main.put(8, i == 0 ? 27 : 0);
    main.put(16, 0xffff);
    std::ranges::copy(main.data, bytes.begin());

    Bits cs;
    cs.put(32, 0x5a5a5a5a); cs.put(10, 127); cs.put(4, 1); cs.put(3, 0);
    cs.put(5, 0); cs.put(5, 1); cs.put(3, 4); cs.put(2, 0);
    cs.put(3, 6); cs.put(3, 6); cs.put(24, 0xffffff);
    cs.put(12, 0); cs.put(3, 5); cs.put(6, 0); cs.put(16, 0xffff);
    std::ranges::copy(cs.data, bytes.begin() + 192);
    const auto result = CoreDecoder{CoreDecoder::Output::es}.decode(bytes);
    CHECK(result && result.speakers == order);
    int peak = 0;
    for (unsigned i = 0; i < result.frames; ++i) {
        CHECK(q23(result, i, 4) == q23(result, i, 6));
        peak = std::max(peak, q23(result, i, 6));
    }
    CHECK(peak > 0);
}

// XLL residuals reference the original folded Core surrounds. The
// supplementary set removes the reconstructed Cs from both channels.
void residual() {
    const unsigned matrix[]{497, 256, 497, 256, 497, 256, 497, 473, 497, 473, 497, 256};
    Bytes body;
    append_sets(body, {{6, 0, 0x3f}, {1, 6, 0x40, true, 0, matrix}}, 24);
    Bits primary;
    primary.data.assign(body.begin(), body.begin() + 14);
    primary.data[1] &= 0xfe; // nResidualChEncode, Rs
    primary.data[2] &= 0x7f; // Ls
    primary.crc();
    std::ranges::copy(primary.data, body.begin());
    auto hd = wrap_xll(xll_frame(body, 2), 7, 24, true, true, 512, true, 0x1f);
    Bits header;
    header.data.assign(hd.begin(), hd.begin() + 34);
    header.data[21] |= 0x10; // Table 7-15: Core + XCh + XLL
    header.crc(5);
    std::ranges::copy(header.data, hd.begin());
    auto bytes = xch(0);
    const auto base = CoreDecoder{}.decode(bytes);
    const auto es = CoreDecoder{CoreDecoder::Output::es}.decode(bytes);
    bytes.insert(bytes.end(), hd.begin(), hd.end());
    const auto bed = CoreDecoder{CoreDecoder::Output::xll}.decode(bytes);
    CHECK(base && es && bed && bed.speakers == order && bed.frames == 512);
    for (unsigned i = 0; i < bed.frames; ++i) {
        const auto cs = q23(es, i, 6) + sample(6, i);
        CHECK(q23(bed, i, 6) == cs);
        for (unsigned c : {4u, 5u})
            CHECK(q23(bed, i, c) == q23(base, i, c) + sample(c - 1, i) - contribution(cs));
    }
    // Declaring the XCh dependency requires a matching Core extension.
    bytes[10] &= 0xef;
    CHECK(!CoreDecoder{CoreDecoder::Output::xll}.decode(bytes));
}

void boundaries() {
    CoreDecoder decoder{CoreDecoder::Output::es};
    CHECK(!decoder.decode(core(192, true)));
    constexpr struct { unsigned offset; std::uint8_t mask; } errors[]{
        {5, 0x04}, {6, 0x80}, {7, 0x18}, {23, 0x80} // AMODE, PCHS, self-referencing JOINX, DSYNC
    };
    for (const auto [offset, mask] : errors) {
        auto bytes = xch(0);
        bytes[192 + offset] ^= mask;
        CHECK(CoreDecoder{}.decode(bytes));
        decoder.reset();
        const auto result = decoder.decode(bytes);
        CHECK(!result && result.failure == DtsDecodeFailure::corrupt && result.pcm.empty());
    }
}
} // namespace

int main() {
    discrete();
    joint();
    residual();
    boundaries();
}
