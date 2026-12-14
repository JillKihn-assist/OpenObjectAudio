// SPDX-License-Identifier: Apache-2.0
#include <ooa/mhas_probe.hpp>

#include <array>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

void incomplete(Bytes prefix) {
    const auto partial = probe_mhas_packet(prefix);
    CHECK(partial.status == MhasStatus::need_input);
    CHECK(partial.consumed_bytes == 0 && partial.error.empty() && partial.packet.payload.empty());
    const auto final = probe_mhas_packet(prefix, true);
    CHECK(final.status == MhasStatus::error);
    CHECK(final.consumed_bytes == 0 && !final.error.empty() && final.packet.payload.empty());
}

void sequence() {
    // Opaque test bodies. A sync pattern inside the frame belongs to its payload.
    constexpr std::uint8_t stream[]{
        0xc0, 0x01, 0xa5,
        0x28, 0x02, 0x0b, 0x19,
        0x68, 0x01, 0x80,
        0x48, 0x05, 0xc0, 0x01, 0xa5, 0x00, 0xaa,
        0x58, 0x70, 0x02, 0x00, 0xbb,
        0x00, 0x00,
    };
    struct Expected {
        unsigned type, label, header, payload;
    };
    constexpr Expected packets[]{
        {6, 0, 2, 1}, {1, 1, 2, 2}, {3, 1, 2, 1}, {2, 1, 2, 5}, {2, 17, 3, 2}, {0, 0, 2, 0},
    };
    Bytes input(stream);
    for (const auto& [type, label, header, payload] : packets) {
        const auto total = header + payload;
        for (unsigned size = 1; size < total; ++size) incomplete(input.first(size));
        for (const auto& result : {probe_mhas_packet(input.first(total)), probe_mhas_packet(input, true)}) {
            CHECK(result.status == MhasStatus::packet_ready && result.error.empty());
            CHECK(result.consumed_bytes == total);
            CHECK(result.packet.type == type && result.packet.label == label);
            CHECK(result.packet.header_bytes == header && result.packet.payload.size() == payload);
            CHECK(result.packet.payload.data() == input.data() + header);
        }
        input = input.subspan(total);
    }
    CHECK(input.empty());
    CHECK(probe_mhas_packet(input).status == MhasStatus::need_input);
    const auto end = probe_mhas_packet(input, true);
    CHECK(end.status == MhasStatus::end && end.consumed_bytes == 0 && end.error.empty());
}

void escaped_fields() {
    auto packet = [](std::initializer_list<std::uint8_t> header, unsigned type,
                     std::uint64_t label, std::size_t length) {
        std::vector<std::uint8_t> bytes(header);
        const auto packet_size = header.size() + length;
        bytes.resize(packet_size + 1, 0x5a);
        bytes.back() = 0xcc;
        for (std::size_t i = 1; i <= header.size(); ++i) incomplete(Bytes(bytes).first(i));
        incomplete(Bytes(bytes).first(packet_size - 1));
        const auto result = probe_mhas_packet(bytes);
        CHECK(result.status == MhasStatus::packet_ready && result.consumed_bytes == packet_size);
        CHECK(result.packet.type == type && result.packet.label == label);
        CHECK(result.packet.header_bytes == header.size());
        CHECK(result.packet.payload.size() == length && result.packet.payload.back() == 0x5a);
    };
    // Last value before an escape, first value after it, and maximal label.
    packet({0x58, 0x00, 0x01}, 2, 3, 1);
    packet({0xff, 0xdf, 0xf0, 0x01}, 261, 257, 1);
    packet({0xff, 0xe0, 0x1f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x01}, 262, 258, 1);
    packet({0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf8, 0x01}, 517, 4'294'967'553ULL, 1);
    packet({0xe0, 0x27, 0xfe}, 8, 0, 2046);
    packet({0xe0, 0x27, 0xff, 0x00, 0x00, 0x00}, 8, 0, 2047);
    packet({0xe0, 0x27, 0xff, 0x00, 0x00, 0x0c}, 8, 0, 2059);
    packet({0xe0, 0x27, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x49}, 8, 0, 16'779'335);

    std::array<std::uint8_t, 15> max_header;
    max_header.fill(0xff);
    for (std::size_t i = 1; i <= max_header.size(); ++i) incomplete(Bytes(max_header).first(i));
    packet({0xe0, 0xb8, 0x68, 0x01}, 12, 16, 1);
    packet({0xe1, 0xbf, 0xf8, 0x00, 0x00, 0x37, 0xf8, 0x01}, 20, 2049, 1);
}

void control_payloads() {
    // All these types use the 11-bit type field and label zero. A valid
    // following sync must never complete an undersized control field.
    auto control = [](unsigned type, Bytes body, bool valid) {
        const auto header = 0xe00000U | ((type - 7) << 13) | body.size();
        std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(header >> 16),
                                        static_cast<std::uint8_t>(header >> 8),
                                        static_cast<std::uint8_t>(header)};
        bytes.insert(bytes.end(), body.begin(), body.end());
        const auto packet_size = bytes.size();
        bytes.insert(bytes.end(), {0xc0, 0x01, 0xa5});
        for (bool at_end : {false, true}) {
            const auto result = probe_mhas_packet(bytes, at_end);
            CHECK(result.status == (valid ? MhasStatus::packet_ready : MhasStatus::error));
            CHECK(result.consumed_bytes == (valid ? packet_size : 0));
            CHECK(result.packet.payload.size() == (valid ? body.size() : 0));
        }
        if (valid) incomplete(Bytes(bytes).first(packet_size - 1));
    };
    constexpr std::uint8_t crc[]{0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    struct Crc { unsigned type, size; };
    for (auto [type, size] : {Crc{9, 2}, Crc{10, 4}, Crc{15, 3}, Crc{16, 5}}) {
        control(type, Bytes(crc).first(size - 1), false);
        control(type, Bytes(crc).first(size), true);
        control(type, Bytes(crc).first(size + 1), false);
    }

    constexpr std::uint8_t short_value[]{0x80, 0x01, 0x00, 0x00, 0x00};
    constexpr std::uint8_t medium_value[]{0xff, 0xff, 0x00, 0x00, 0x00};
    constexpr std::uint8_t long_value[]{0xff, 0xff, 0xff, 0xff, 0xff, 0x01, 0x02, 0x03, 0x04};
    for (unsigned type : {7U, 14U}) {
        control(type, Bytes(short_value).first(1), false);
        control(type, Bytes(short_value).first(2), true);
        control(type, short_value, false);
        control(type, Bytes(medium_value).first(2), false);
        control(type, medium_value, true);
        control(type, Bytes(long_value).first(5), false);
        control(type, Bytes(long_value).first(8), type == 7);
        control(type, long_value, type == 14);
    }
    control(14, {}, false);
    control(14, Bytes(crc).first(1), true); // Fullness field absent.
    control(14, Bytes(crc).first(2), false);
}

void malformed() {
    auto reject = [](std::initializer_list<std::uint8_t> bytes) {
        for (bool at_end : {false, true}) {
            const auto result = probe_mhas_packet(bytes, at_end);
            CHECK(result.status == MhasStatus::error && !result.error.empty());
            CHECK(result.consumed_bytes == 0 && result.packet.payload.empty());
        }
    };
    reject({0xc8, 0x01, 0xa5}); // Sync with nonzero label.
    reject({0xc0, 0x00});
    reject({0xc0, 0x02}); // Impossible sync length, even before the payload arrives.
    reject({0xc0, 0x01, 0x5a, 0xc0, 0x01, 0xa5});
    reject({0xe0, 0x00, 0x03}); // Sync gap cannot have a three-byte field.
    reject({0xe0, 0x40, 0x01}); // CRC16 cannot fit in the declared byte.
    reject({0xe0, 0xe7, 0xff, 0x00, 0x00, 0x00}); // Oversized buffer info, header only.
    reject({0x08, 0x00}); // Fill with nonzero label.
    reject({0x20, 0x01, 0x0b});
    reject({0x40, 0x01, 0x80});
    reject({0x60, 0x01, 0x80});
    reject({0x28, 0x00});
    reject({0x48, 0x00});
    reject({0x68, 0x00});
    reject({0xe0, 0xb8, 0x70, 0x01, 0x80}); // Interaction on a substream.
    reject({0xe1, 0xbf, 0xf8, 0x00, 0x00, 0x37, 0xf0, 0x01, 0x80}); // PCM label 2048.
}
} // namespace

int main() try {
    sequence();
    escaped_fields();
    control_payloads();
    malformed();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
