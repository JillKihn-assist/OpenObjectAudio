// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreDecoder;
using enum SpeakerRole;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct Matrix {
    bool embedded{true};
    unsigned scale{55}, coefficient{119}, left{0x200}, right{0x400};
};

// Tables 6-21 to 6-25. Separate rear pulses and a single CRC-protected
// set. The first two side feeds come from the compatible Core.
Bytes xxch(Matrix mix = {}, unsigned layout = 0x627) {
    Bits set;
    set.put(7, 20); set.put(3, 1); set.put(5, 6); // Lsr/Rsr
    set.put(1, 1); set.put(1, mix.embedded); set.put(6, mix.scale);
    set.put(11, mix.left); set.put(11, mix.right);
    set.put(7, mix.coefficient); set.put(7, mix.coefficient);
    set.put(10, 0); set.put(5, 1); set.put(5, 1); set.put(10, 0);
    for (unsigned i = 0; i < 4; ++i) set.put(3, 6);
    set.put(24, 0xffffff); set.put(24, 0xffffff);
    set.crc();
    Bits audio;
    for (unsigned sf = 0; sf < 2; ++sf) {
        audio.put(4, 0);
        for (unsigned c = 0; c < 2; ++c) audio.put(10, 11 << 5);
        audio.put(7, 110); audio.put(7, 110);
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned i = 0; i < 8; ++i) audio.put(8, i == c + sf ? (c ? 221 : 17) : 0);
        audio.put(16, 0xffff);
    }
    Bits frame;
    frame.put(32, 0x47004a03); frame.put(6, 10); frame.put(1, 1); frame.put(5, 10);
    frame.put(2, 0); frame.put(14, static_cast<unsigned>(set.data.size() + audio.data.size()) - 1);
    frame.put(11, layout); frame.crc(4);
    frame.data.insert(frame.data.end(), set.data.begin(), set.data.end());
    frame.data.insert(frame.data.end(), audio.data.begin(), audio.data.end());
    return frame.data;
}

Bytes packet(const Bytes& payload) {
    const auto size = static_cast<unsigned>(payload.size());
    Bits h;
    h.put(32, 0x64582025); h.put(11, 0); h.put(8, 35); h.put(16, size + 35);
    h.put(1, 1); h.put(2, 2); h.put(10, 0); h.put(1, 1); h.put(8, 1); h.put(1, 0);
    h.put(16, size - 1);
    const auto end = h.count + 16 * 8;
    h.put(9, 15); h.put(6, 0); h.put(5, 23); h.put(4, 12); h.put(8, 7);
    h.put(4, 9); h.put(2, 2); h.put(12, 0x84b); h.put(3, 0);
    h.put(4, 0); h.put(12, 0x041); h.put(14, size - 1);
    while (h.count < end) h.put(1, 0);
    h.put(1, 1);
    h.data.resize(34);
    h.crc(5);
    auto result = core(192, true, 7);
    result.insert(result.end(), h.data.begin(), h.data.end());
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}

auto decode(const Bytes& payload) {
    return CoreDecoder{CoreDecoder::Output::hra}.decode(packet(payload));
}

void presentation() {
    const auto plain = decode(xxch({.embedded = false}));
    const auto folded = decode(xxch());
    auto pairs = packet(xxch());
    pairs[12] |= 0x30; // C.3.5: SUMF and SUMS on the primary pairs
    const auto sums = CoreDecoder{CoreDecoder::Output::hra}.decode(pairs);
    const auto cross = decode(xxch({.scale = 41, .coefficient = 61, .left = 0x400, .right = 0x200}));
    const std::vector<SpeakerRole> order{front_left, front_right, centre, lfe, side_left, side_right,
                                         rear_left, rear_right};
    CHECK(plain && folded && sums && cross && plain.speakers == order && folded.speakers == order);
    CHECK(folded.profile == DtsPcmProfile::hd_hra && folded.frames == 512 && folded.sample_rate == 48000);
    const auto pcm = [](const DtsPcmResult& frame, unsigned i, unsigned ch) {
        return static_cast<std::int64_t>(frame.pcm.at(8 * i + ch) * 0x1p23f);
    };
    // Q23 responses at sample 250 from independent FFmpeg +bitexact decoding.
    CHECK(pcm(folded, 250, 6) == 822091 && pcm(folded, 250, 7) == -356384);
    for (unsigned i = 0; i < folded.frames; ++i) {
        for (unsigned ch = 0; ch < 8; ++ch) {
            const auto source = pcm(plain, i, ch);
            if (ch >= 6) {
                CHECK(pcm(folded, i, ch) == source && pcm(sums, i, ch) == source);
                continue;
            }
            auto pair = source;
            if (ch == 0 || ch == 4) pair += pcm(plain, i, ch + 1);
            if (ch == 1 || ch == 5) pair = pcm(plain, i, ch - 1) - source;
            const auto removal = ch < 4 ? 0 : (pcm(plain, i, ch + 2) * 32767 + 16384) >> 15;
            CHECK(pcm(folded, i, ch) == ((source * 92682 + 32768) >> 16) - removal);
            CHECK(pcm(sums, i, ch) == ((pair * 92682 + 32768) >> 16) - removal);

            // D.11 row 160. The product with negative unity lands on
            // a half step and must round toward positive infinity.
            auto value = (source * 207243 + 32768) >> 16;
            if (ch >= 4) value -= (pcm(plain, i, ch == 4 ? 7 : 6) * -103621 + 16384) >> 15;
            CHECK(pcm(cross, i, ch) == std::clamp<std::int64_t>(value, -8388608, 8388607));
        }
    }
}

// Two X96 sets matching Core and XXCH respectively. Only Lsr codes
// band 32. Rsr inherits its pulse at unity through JOINX96.
void high_band() {
    Bits sets[2];
    for (unsigned s = 0; s < 2; ++s) {
        auto& set = sets[s];
        const unsigned channels = s ? 2 : 5;
        set.put(7, s ? 9 : 19); set.put(1, 0);
        for (unsigned i = 0; i < channels; ++i) set.put(6, s && !i ? 32 : 31);
        for (unsigned i = 0; i < channels; ++i) set.put(3, s && i ? 2 : 0);
        for (unsigned i = 0; i < channels; ++i) set.put(3, 5);
        for (unsigned i = 0; i < channels; ++i) set.put(3, 7);
        for (unsigned i = 0; i < channels; ++i) set.put(12, 0xfff);
        set.crc();
        Bits audio;
        for (unsigned sf = 0; sf < 2; ++sf) {
            if (s) {
                audio.put(1, 0); audio.put(3, 3); audio.put(6, 46);
                audio.put(3, 5); audio.put(6, 0);
                audio.put(10, sf ? 311 : 313); audio.put(10, 312);
            }
            audio.put(16, 0xffff);
        }
        set.data.insert(set.data.end(), audio.data.begin(), audio.data.end());
    }
    Bits header;
    header.put(32, 0x1d95f262); header.put(6, 11); header.put(4, 8);
    header.put(1, 1); header.put(2, 1);
    for (const auto& set : sets) header.put(12, static_cast<unsigned>(set.data.size()) - 1);
    header.put(3, 4); header.put(3, 1);
    header.crc(4);
    for (const auto& set : sets) header.data.insert(header.data.end(), set.data.begin(), set.data.end());
    const auto base = core(192, true);
    const auto frame = probe_dts_frame(base, true).frame;
    const auto bands = dts::CoreSubbands{}.decode(frame, dts::CoreExtension::x96,
                                                   {.x96 = header.data, .xxch = xxch()});
    CHECK(bands.x96.size() == 7);
    CHECK(bands.x96[5][0][32] == 144544 && bands.x96[5][8][32] == -144544);
    for (unsigned i = 0; i < 16; ++i) CHECK(bands.x96[6][i][32] == bands.x96[5][i][32]);
}

void boundaries() {
    for (auto bytes : {xxch({.scale = 10}), xxch({.coefficient = 126}), xxch({.left = 0x80}),
                       xxch({}, 0x3f)}) {
        const auto result = decode(bytes);
        CHECK(!result && result.pcm.empty());
    }
    for (unsigned index : {10u, 31u, 53u}) {
        auto data = xxch();
        data[index] ^= 1;
        CHECK(!decode(data));
    }
    auto short_set = xxch();
    short_set.pop_back();
    CHECK(!decode(short_set));
}
} // namespace

int main() {
    presentation();
    high_band();
    boundaries();
}
