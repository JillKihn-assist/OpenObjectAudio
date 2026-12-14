// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_mat.hpp>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;
using Buffer = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

template <std::size_t N> consteval auto hex(const char (&s)[N]) {
    static_assert(N % 2 == 1);
    std::array<std::uint8_t, N / 2> bytes{};
    for (std::size_t i = 0; i < N - 1; ++i) {
        const int digit = s[i] <= '9' ? s[i] - '0' : s[i] - 'a' + 10;
        bytes[i / 2] = static_cast<std::uint8_t>(bytes[i / 2] * 16 + digit);
    }
    return bytes;
}

// truehd_probe.py, two channels, input_timing = -40 modulo 65536.
constexpr auto major = hex("801bffd8f8726fba0007800fb752000000008c7f101400000000000000004ca0200a"
                           "f1ea0000011000000000000000000002d280f3d8");

// Minor sync with one unprotected substream and a recognizable opaque body.
Buffer minor(std::uint16_t timing, std::size_t length = 18) {
    Buffer unit(length);
    const auto word = [&](std::size_t at, std::size_t value) {
        unit[at] = static_cast<std::uint8_t>(value >> 8);
        unit[at + 1] = static_cast<std::uint8_t>(value);
    };
    word(0, length / 2);
    word(2, timing);
    word(4, 0x4000 + (length - 6) / 2);
    unsigned parity = 15;
    for (auto byte : Bytes(unit).first(6)) parity ^= byte ^ (byte >> 4);
    unit[0] |= static_cast<std::uint8_t>(parity << 4);
    for (std::size_t i = 6; i < length; ++i) unit[i] = static_cast<std::uint8_t>(i + timing);
    return unit;
}

// Reference in wire byte order. Fixed portions captured from FFmpeg 9.1
// -f truehd -i pipe:0 -c:a copy -f spdif pipe:1 on synthetic streams.
Buffer period() {
    Buffer expected(61440);
    std::ranges::copy(hex("72f81f4e1600f0ef9e070300018401010080a556f43b83818049e077"), expected.begin());
    std::ranges::copy(hex("c1c34942fa3b83828049e077"), expected.begin() + 30716);
    std::ranges::copy(hex("c2c3c4c0000000000000000000001197"), expected.begin() + 61416);
    return expected;
}

void place(Buffer& expected, std::size_t offset, Bytes au) {
    for (std::size_t i = 0; i < au.size(); ++i) expected.at(offset + i) = au[i ^ 1U];
}

void compare(const TruehdMatResult& result, const Buffer& expected, unsigned rate = 192000) {
    CHECK(result.error.empty() && result.bursts.size() == 1);
    const auto& burst = result.bursts.front();
    CHECK(burst.carrier_rate_hz == rate && burst.carrier_channels == 8 && burst.carrier_frames == 3840);
    CHECK(burst.pc == 0x16 && burst.pd == 61424);
    CHECK(burst.bytes == expected);
}

void pending(const TruehdMatResult& result) {
    CHECK(result.error.empty() && result.bursts.empty());
}

void rates_and_wrap() {
    // Major sync CRCs from truehd_probe.py. The FIFO clock wraps on AU 2.
    struct Rate { unsigned code, ticks, carrier, crc; };
    constexpr Rate rates[]{{0, 40, 192000, 0x4ca0}, {1, 80, 192000, 0x3c09}, {2, 160, 192000, 0xadf2},
                           {8, 40, 176400, 0xc99f}, {9, 80, 176400, 0xb936}, {10, 160, 176400, 0x28cd}};
    TruehdMatPacker packer;
    for (const auto& rate : rates) {
        packer.reset();
        auto first = major;
        first[8] = static_cast<std::uint8_t>(rate.code << 4);
        first[30] = static_cast<std::uint8_t>(rate.crc >> 8);
        first[31] = static_cast<std::uint8_t>(rate.crc);
        pending(packer.push(first));
        auto expected = period();
        place(expected, 28, first);
        for (unsigned i = 1; i < 49; ++i) {
            const auto au = minor(static_cast<std::uint16_t>(i * rate.ticks - 40));
            const auto result = packer.push(au);
            const auto slot = i % 24;
            if (!slot) {
                compare(result, expected, rate.carrier);
                expected = period();
            } else {
                pending(result);
            }
            place(expected, slot ? slot * 2560 + 8 : 28, au);
        }
        compare(packer.finish(), expected, rate.carrier);
        pending(packer.finish());
        CHECK(packer.push(first).error == "closed");
    }
}

void irregular_and_split() {
    TruehdMatPacker packer;
    pending(packer.push(major));
    auto expected = period();
    place(expected, 28, major);
    // Start 180 bytes before the middle marker. The next AU's position
    // still follows input_timing, independent of the inserted marker.
    const auto a = minor(437, 300);
    pending(packer.push(a));
    place(expected, 30536, Bytes(a).first(180));
    place(expected, 30728, Bytes(a).subspan(180));
    const auto b = minor(470);
    pending(packer.push(b));
    place(expected, 32648, b);
    const auto c = minor(919, 820);
    place(expected, 61384, Bytes(c).first(32));
    compare(packer.push(c), expected);
    expected = period();
    place(expected, 28, Bytes(c).subspan(32));
    const auto d = minor(960);
    pending(packer.push(d));
    place(expected, 2568, d);
    compare(packer.finish(), expected);

    packer.reset();
    pending(packer.push(major));
    auto first = period();
    place(first, 28, major);
    // One late arrival closes both the previous period and the one it straddles.
    const auto late = minor(1879, 300);
    const auto pair = packer.push(late);
    CHECK(pair.error.empty() && pair.bursts.size() == 2 && pair.bursts[0].bytes == first);
    expected = period();
    place(expected, 61384, Bytes(late).first(32));
    CHECK(pair.bursts[1].bytes == expected);
    expected = period();
    place(expected, 28, Bytes(late).subspan(32));
    compare(packer.finish(), expected);

    packer.reset();
    pending(packer.push(major));
    const auto exact = minor(919, 32);
    place(first, 61384, exact);
    compare(packer.push(exact), first);
    pending(packer.finish());
}

void object_tail() {
    // Four substreams, fourth presentation and in-band Evolution/OAMD
    // from the native decoder fixture in truehd_decoder_tests.cpp.
    constexpr auto object = hex("3063ffc8f8726fba0007804fb752100000008c7f43fc00000000000000011f9ebc00b1bd200e202120312046"
                                "f1eafff0011000000008420000000003fe8a0480010120008040f54f"
                                "f1eafff025500000000842000000000210620ab88a0480030120010048005012001804007bc3"
                                "f1ebfff067700000000842000000000210620a30eb88a04800701200200466b9"
                                "f1ecfff08bb00000000842000000000210620a30e4125174e8a048009012002804800b01200300401494"
                                "9006000902e01c20417800200067");
    TruehdMatPacker packer;
    pending(packer.push(object));
    auto expected = period();
    place(expected, 28, object);
    compare(packer.finish(), expected);
}

void errors() {
    TruehdMatPacker packer;
    CHECK(packer.finish().error == "empty_stream");
    packer.reset();
    CHECK(packer.push(Bytes(major).first(10)).error == "truncated_unit");
    packer.reset();
    Buffer doubled(major.begin(), major.end());
    doubled.insert(doubled.end(), major.begin(), major.end());
    CHECK(packer.push(doubled).error == "trailing_unit_data");
    packer.reset();
    auto damaged = major;
    damaged[30] ^= 1;
    CHECK(packer.push(damaged).error == "major_crc");
    packer.reset();
    pending(packer.push(major));
    const auto overlap = packer.push(minor(65497));
    CHECK(overlap.error == "mat_timing_overlap" && overlap.byte_offset == major.size());
    CHECK(packer.push(minor(0)).error == overlap.error);
    CHECK(packer.finish().bursts.empty() && packer.finish().error == overlap.error);
    packer.reset();
    pending(packer.push(major));
    CHECK(packer.push(minor(1880)).error == "mat_timing_gap");
}
} // namespace

int main() try {
    rates_and_wrap();
    irregular_and_split();
    object_tail();
    errors();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
