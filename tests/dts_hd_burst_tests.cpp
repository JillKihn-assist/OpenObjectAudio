// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_access_unit.hpp>
#include <ooa/dts_hd_burst.hpp>
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Data = std::vector<std::uint8_t>;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// A 48 kHz stereo core and an ExSS 0 carrying one XLL fragment without
// sync. Only the framing is coded. CRCs were computed with binascii.crc_hqx.
Data unit(unsigned samples, unsigned extension_bytes, unsigned crc) {
    auto au = dts_fixture::core(1024);
    au[5] = static_cast<std::uint8_t>((samples / 32 - 1) << 2);
    std::uint8_t hd[]{
        0x64, 0x58, 0x20, 0x25, 0, 0x03, 0x60, 0, 0x18, 0, 0x80, 0x80, 0, 0x01,
        0x40, 0x5f, 0, 0x70, 0x80, 0x10, 0x08, 0, 0, 0, 0, 0,
        static_cast<std::uint8_t>(crc >> 8), static_cast<std::uint8_t>(crc)};
    const auto put = [&](unsigned offset, unsigned width, unsigned value) {
        for (unsigned bit = 0; bit < width; ++bit, ++offset)
            if (value & (1U << (width - bit - 1)))
                hd[offset / 8] |= 128U >> (offset % 8);
    };
    put(51, 16, extension_bytes - 1);
    put(70, 3, samples / 512 - 1);
    put(90, 16, extension_bytes - sizeof(hd) - 1);  // Asset
    put(165, 16, extension_bytes - sizeof(hd) - 1); // XLL
    au.insert(au.end(), std::begin(hd), std::end(hd));
    for (unsigned i = 0; i < extension_bytes - sizeof(hd); ++i)
        au.push_back(static_cast<std::uint8_t>((0x70 + i) % 255));
    return au;
}

void rejected(Bytes input) {
    const auto result = pack_iec61937_dts_hd(input);
    CHECK(!result.error.empty() && result.burst.bytes.empty());
    CHECK(result.byte_offset <= input.size());
}

void verify(Bytes au, unsigned frames, unsigned pc, unsigned pd, unsigned lanes = 8) {
    const auto result = lanes == 8 ? pack_iec61937_dts_hd(au)
                                   : DtsHdBurstPacker(DtsHdBurstPacker::Carrier::two_channel).push(au);
    CHECK(result.error.empty());
    const auto& b = result.burst;
    CHECK(b.carrier_rate_hz == 192000 && b.carrier_channels == lanes);
    CHECK(b.carrier_frames == frames && b.bytes.size() == frames * lanes * 2);
    CHECK(b.pc == pc && b.pd == pd);
    const auto word = [&](unsigned i) -> unsigned { return b.bytes.at(i * 2) | (b.bytes.at(i * 2 + 1) << 8); };
    // FFmpeg 9.1 spdif -dtshd_rate 768000, little-endian words.
    CHECK(word(0) == 0xf872 && word(1) == 0x4e1f && word(2) == pc && word(3) == pd);
    CHECK(word(4) == 0x0100 && !word(5) && !word(6) && !word(7) && word(8) == 0xfefe);
    CHECK(word(9) == au.size());
    auto recovered = b.bytes;
    for (std::size_t i = 20; i < recovered.size(); i += 2)
        std::swap(recovered[i], recovered[i + 1]);
    CHECK(std::ranges::equal(au, Bytes(recovered).subspan(20, au.size())));
    CHECK(std::ranges::all_of(Bytes(recovered).subspan(20 + au.size()), [](auto v) { return !v; }));
}

void boundaries() {
    // A complete carrier frame, then a single byte spilling into the next.
    verify(unit(512, 76, 0xa77f), 2048, 0x0411, 0x0458);
    verify(unit(512, 77, 0xcbd8), 2048, 0x0411, 0x0468);
    verify(unit(1024, 64, 0x1027), 4096, 0x0511, 0x0458);
    verify(unit(512, 31708, 0xa34d), 2048, 0x0411, 0x7fe8);
    verify(unit(1024, 64476, 0xa3a3), 4096, 0x0511, 0xffe8);
    verify(unit(1024, 64, 0x1027), 4096, 0x0311, 0x0458, 2);
    verify(unit(2048, 64, 0xe016), 8192, 0x0411, 0x0458, 2);
    for (const auto& au : {unit(512, 31709, 0x0ca4), unit(1024, 64477, 0x0c4a),
                           unit(2048, 64, 0xe016)}) {
        const auto parsed = inspect_dts_access_unit(au, true);
        CHECK(parsed.status == DtsProbeStatus::frame_ready && parsed.has_hd());
        rejected(au);
    }
}

void standalone() {
    using namespace dts_fixture;
    // An incomplete XLL contribution still occupies the declared ExSS
    // interval. Its payload length does not determine the carrier clock.
    const auto packet = [](unsigned ticks, bool declare = true, unsigned clock = 1, unsigned bytes = 16) {
        return wrap_xll(Data(bytes, 0x55), 2, 24, false, false, ticks, declare, 0, 7, clock);
    };
    DtsHdBurstPacker packer(DtsHdBurstPacker::Carrier::two_channel);
    const auto inherited = packet(512, false);
    CHECK(!packer.push(inherited).error.empty());
    for (unsigned code : {2u, 3u, 4u, 5u}) {
        const auto ticks = 128u << code;
        const auto max_au = 16 * ticks - 36; // preamble, wrapper and 16-byte alignment
        const auto result = packer.push(packet(ticks, true, 1, max_au - 36));
        const auto& b = result.burst;
        CHECK(result.error.empty() && b.pc == (code << 8 | 17));
        CHECK(b.carrier_rate_hz == 176400 && b.carrier_channels == 2);
        CHECK(b.carrier_frames == 4 * ticks && b.pd == 16 * ticks - 24);
        CHECK(!packer.push(packet(ticks, true, 1, max_au - 35)).error.empty());
        // Failed replacement of the clock or its duration is transactional.
        CHECK(!packer.push(packet(1536, true, 2)).error.empty());
        const auto next = packer.push(inherited);
        CHECK(next.error.empty() && next.burst.carrier_rate_hz == 176400 && next.burst.pc == b.pc);
        packer.reset();
        CHECK(!packer.push(inherited).error.empty());
    }
    const auto absent = exss(2, 16, true, false, 512, false);
    CHECK(packer.push(packet(512)).error.empty());
    CHECK(!packer.push(absent).error.empty());
    CHECK(packer.push(inherited).error.empty());
}

void inherited_duration() {
    constexpr unsigned core_bytes = 192;
    const auto fragment = [](unsigned samples) {
        auto au = dts_fixture::core(core_bytes);
        au[5] = static_cast<std::uint8_t>((samples / 32 - 1) << 2);
        const auto hd = dts_fixture::exss(2, 16, true, false, samples, false);
        au.insert(au.end(), hd.begin(), hd.end());
        return au;
    };
    const auto short_au = fragment(512), long_au = fragment(1024);
    DtsHdBurstPacker packer;
    const auto accept = [&](Bytes au, unsigned frames) {
        const auto result = packer.push(au);
        CHECK(result.error.empty() && result.burst.carrier_frames == frames);
        CHECK(result.burst.bytes == pack_iec61937_dts_hd(au).burst.bytes);
    };
    const auto mismatch = [&](Bytes au) {
        const auto result = packer.push(au);
        CHECK(result.error == "dts_substream_duration_mismatch");
        CHECK(result.byte_offset == core_bytes && result.burst.bytes.empty());
    };

    accept(unit(512, 76, 0xa77f), 2048);
    accept(short_au, 2048);
    // A rejected declaration must leave the previous duration in effect.
    CHECK(!packer.push(unit(1024, 64477, 0x0c4a)).error.empty());
    mismatch(long_au);
    accept(unit(1024, 64, 0x1027), 4096);
    accept(long_au, 4096);
    mismatch(short_au);
    packer.reset();
    accept(short_au, 2048);
    accept(long_au, 4096);
}

void require_complete_au() {
    auto au = dts_fixture::core(1024);
    const auto extension = dts_fixture::exss(2, 16, true);
    au.insert(au.end(), extension.begin(), extension.end());
    verify(au, 2048, 0x0411, 0x0c58);
    rejected({});
    rejected(Bytes(au).first(1024)); // Standalone core
    rejected(Bytes(au).subspan(1024)); // Standalone extension
    rejected(Bytes(au).first(au.size() - 1));
    auto two = au;
    two.insert(two.end(), au.begin(), au.end());
    rejected(two);
    au[7] = 0xc0; // Core size 1021, then three alignment bytes.
    std::fill_n(au.begin() + 1021, 3, 0);
    verify(au, 2048, 0x0411, 0x0c58);
    au[1022] = 1;
    rejected(au);
    au[1022] = 0;
    au[1024 + 35] ^= 1; // ExSS header CRC
    rejected(au);
}

void reject_core_only_asset() {
    auto au = unit(512, 64, 0xe361);
    // Clear the XLL flag and its size. Mask 0x001 refers only to the
    // separate core, even though the enclosing ExSS has a valid CRC.
    au[1024 + 19] = au[1024 + 21] = au[1024 + 22] = 0;
    const auto parsed = inspect_dts_access_unit(au, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready && parsed.has_hd());
    CHECK(parsed.hd.assets[0].component_mask == 1);
    rejected(au);
}
} // namespace

int main() try {
    boundaries();
    standalone();
    inherited_duration();
    require_complete_au();
    reject_core_only_asset();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
