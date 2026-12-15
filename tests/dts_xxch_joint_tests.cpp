// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xxch.hpp"

#include <stdexcept>

namespace {
using namespace ooa;
using dts_fixture::Bits;
using dts_fixture::Bytes;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// Five distinct positive pulses in band 2. A Core reference, including
// Rss immediately before the rear pair, is distinguishable from Lsr.
Bytes primary() {
    Bits b;
    b.data = dts_fixture::core(192, true);
    b.data.resize(13); // Keep the fixed header through DIALNORM.
    b.count = 104;
    b.put(4, 1); b.put(3, 4);
    for (unsigned c = 0; c < 5; ++c) b.put(5, 1);
    for (unsigned c = 0; c < 5; ++c) b.put(5, 2);
    b.put(25, 0);
    for (unsigned c = 0; c < 10; ++c) b.put(3, 6);
    for (unsigned c = 0; c < 5; ++c) b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < 2; ++sf) {
        b.put(20, 0);
        for (unsigned c = 0; c < 5; ++c) b.put(15, 11);
        for (unsigned c = 0; c < 5; ++c) b.put(7, 110);
        b.put(32, 0x002800d8); b.put(8, 90);
        for (unsigned c = 0; c < 5; ++c)
            for (unsigned i = 0; i < 8; ++i) b.put(8, i == c + sf ? 7 * (c + 1) : 0);
        b.put(16, 0xffff);
    }
    b.data.resize(192);
    return b.data;
}

// Tables 6-21, 6-23 and 6-24. Rsr codes its own pulse in band 0 and
// receives band 2 at unity, then +6 dB. The reverse case swaps roles.
Bytes rear_pair(unsigned join, bool reverse = false, bool extra_band = true) {
    Bits set;
    set.put(7, 15); set.put(3, 1); set.put(5, 6); set.put(1, 0); // Lsr, Rsr, no downmix
    const unsigned source = reverse ? 1 : 0;
    for (unsigned field : {0u, 1u}) // SUBS, VQSUB
        for (unsigned ch = 0; ch < 2; ++ch) set.put(5, field + (ch == source && extra_band));
    set.put(3, reverse ? join : 0); set.put(3, reverse ? 0 : join);
    set.put(4, 0);
    for (unsigned i = 0; i < 4; ++i) set.put(3, 6);
    set.put(24, 0xffffff); set.put(24, 0xffffff);
    set.crc();
    Bits audio;
    for (unsigned sf = 0; sf < 2; ++sf) {
        audio.put(4 + extra_band, 0);
        for (unsigned ch = 0; ch < 2; ++ch) {
            if (ch == source) audio.put(extra_band ? 15 : 10, 11);
            else audio.put(10, 11 << 5);
        }
        audio.put(7, 110); audio.put(7, 110);
        audio.put(3, 5);
        if (extra_band) audio.put(6, sf ? 12 : 0);
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto pulse = (ch == source ? 5u : 1u) + sf;
            const auto value = ch == source ? 221u : 11u;
            for (unsigned i = 0; i < 8; ++i) audio.put(8, i == pulse ? value : 0);
        }
        audio.put(16, 0xffff);
    }
    Bits frame;
    frame.put(32, 0x47004a03); frame.put(6, 10); frame.put(1, 1); frame.put(5, 10);
    frame.put(2, 0); frame.put(14, static_cast<unsigned>(set.data.size() + audio.data.size()) - 1);
    frame.put(11, 0x627); frame.crc(4);
    frame.data.insert(frame.data.end(), set.data.begin(), set.data.end());
    frame.data.insert(frame.data.end(), audio.data.begin(), audio.data.end());
    return frame.data;
}

DtsPcmResult decode(const Bytes& rear) {
    auto packet = primary();
    const auto exss = dts_fixture::xxch_exss(false, rear, dts_fixture::XxchLayer::none);
    packet.insert(packet.end(), exss.begin(), exss.end());
    return dts::CoreDecoder{dts::CoreDecoder::Output::hra}.decode(packet);
}

void joint() {
    const auto bytes = primary();
    const auto probe = probe_dts_frame(bytes, true);
    CHECK(probe.status == DtsProbeStatus::frame_ready);
    const auto rear = rear_pair(2);
    const auto bands = dts::CoreSubbands{}.decode(probe.frame, dts::CoreExtension::none, {.xxch = rear});
    CHECK(bands.channels.size() == 7 && bands.channels[6].size() == 16);
    for (unsigned i = 0; i < 16; ++i) {
        const auto& right = bands.channels[6][i];
        CHECK(bands.channels[4][i][2] == (i == 4 || i == 13 ? 1730363 : 0));
        CHECK(bands.channels[5][i][2] == (i == 5 || i == 14 ? -1730363 : 0));
        CHECK(right[0] == (i == 1 || i == 10 ? 543828 : 0));
        // D.3 indices 64 and 76, Q17 gains 131072 and 261523.
        CHECK(right[2] == (i == 5 ? -1730363 : i == 14 ? -3452528 : 0));
    }
    // FFmpeg 9.1 +bitexact Q23 samples in Rss, Lsr, Rsr order.
    const auto frame = decode(rear);
    CHECK(frame && frame.channels == 8 && frame.frames == 512);
    const auto pcm = [&](unsigned i, unsigned ch) { return frame.pcm.at(8 * i + ch) * 0x1p23f; };
    CHECK(pcm(250, 5) == 46112 && pcm(250, 6) == 2468 && pcm(250, 7) == 114474);
    CHECK(pcm(495, 5) == 3826 && pcm(495, 6) == 34263 && pcm(495, 7) == 117041);
}

void reject(const Bytes& rear) {
    const auto frame = decode(rear);
    CHECK(!frame && frame.failure == DtsDecodeFailure::corrupt && frame.pcm.empty());
    CHECK(frame.error == "invalid_dts_core_joint_source");
}
} // namespace

int main() {
    joint();
    // Both Rss and Lsr carry band 2. A set-local reading of JOINX=1
    // selects Lsr, while FFmpeg 9.1 copies Rss in this layout.
    const auto ambiguous = decode(rear_pair(1));
    CHECK(!ambiguous && ambiguous.failure == DtsDecodeFailure::unsupported && ambiguous.pcm.empty());
    CHECK(ambiguous.error == "unsupported_dts_xxch_joint");
    reject(rear_pair(3));               // Self-reference
    reject(rear_pair(3, true));         // Later source
    reject(rear_pair(6));               // Absolute Core + XXCH numbering
    reject(rear_pair(2, false, false)); // No additional source subbands
}
