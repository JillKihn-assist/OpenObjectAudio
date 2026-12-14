// SPDX-License-Identifier: Apache-2.0
#include <ooa/mhas_probe.hpp>

#include <ooa/bit_reader.hpp>

#include <array>

namespace ooa {
namespace {

// ISO/IEC 23003-3, escapedValue. Each all-ones digit contributes its
// full value and extends the field, up to and including the third digit.
bool escaped_value(BitReader& bits, std::array<unsigned, 3> widths, std::uint64_t& value) noexcept {
    value = 0;
    for (const auto width : widths) {
        std::uint64_t part{};
        if (!bits.read(width, part)) return false;
        value += part;
        if (part != (std::uint64_t{1} << width) - 1) break;
    }
    return true;
}

// ISO/IEC 23008-3 §14.4.19. Relationships to other packets (e.g. CRC
// and its following packet) require stream context.
bool valid_label(std::uint16_t type, std::uint64_t label) noexcept {
    switch (type) {
    case 0: case 6: case 7: case 11: case 15: case 16:
        return label == 0; // Fill, sync, sync gap, descriptor, global CRC.
    case 1: case 2: case 3: case 17: case 22:
        return label != 0; // Config, frame, scene, truncation, loudness.
    case 12: case 13:
        return label >= 1 && label <= 16; // Interaction and DRC target the main stream.
    case 20: case 21:
        return label > 2048; // PCM config and data.
    default:
        return true;
    }
}

// ISO/IEC 23008-3:2019/Amd.1 Table 220. Reject impossible declarations
// before asking the caller to buffer the payload.
bool valid_length(std::uint16_t type, std::uint64_t length) noexcept {
    switch (type) {
    case 1: case 2: case 3: return length != 0;
    case 6: return length == 1; // Sync.
    case 7: return length == 2 || length == 5 || length == 8; // Sync gap.
    case 9: return length == 2; // CRC16.
    case 10: return length == 4; // CRC32.
    case 14: return length == 1 || length == 2 || length == 5 || length == 9; // Buffer info.
    case 15: return length == 3; // Global CRCs include a one-byte protection header.
    case 16: return length == 5;
    default: return true;
    }
}

bool valid_control_field(std::uint16_t type, std::span<const std::uint8_t> payload) noexcept {
    BitReader bits(payload);
    std::uint64_t value{};
    if (type == 7)
        return escaped_value(bits, {16, 24, 24}, value) && bits.remaining_bits() == 0;

    // Buffer info starts with a presence bit. If clear, only byte alignment follows.
    if (!bits.read(1, value)) return false;
    if (value == 0) return payload.size() == 1;
    return escaped_value(bits, {15, 24, 32}, value) && bits.remaining_bits() == 0;
}

MhasResult incomplete(bool at_end, std::string_view error) noexcept {
    return at_end ? MhasResult{MhasStatus::error, 0, error} : MhasResult{MhasStatus::need_input};
}

} // namespace

MhasResult probe_mhas_packet(std::span<const std::uint8_t> bytes, bool at_end) noexcept {
    if (bytes.empty() && at_end) return {MhasStatus::end};
    BitReader bits(bytes);
    std::uint64_t type{}, label{}, length{};
    if (!escaped_value(bits, {3, 8, 8}, type) ||
        !escaped_value(bits, {2, 8, 32}, label) ||
        !escaped_value(bits, {11, 24, 24}, length))
        return incomplete(at_end, "truncated MHAS packet header");

    const auto packet_type = static_cast<std::uint16_t>(type);
    if (!valid_label(packet_type, label))
        return {MhasStatus::error, 0, "invalid MHAS label for packet type"};
    if (!valid_length(packet_type, length))
        return {MhasStatus::error, 0, "invalid MHAS payload length for packet type"};

    // The base header is 16 bits. Every extension adds whole bytes.
    const auto header = bits.position() / 8;
    if (length > bytes.size() - header)
        return incomplete(at_end, "truncated MHAS packet payload");
    const auto payload = bytes.subspan(header, static_cast<std::size_t>(length));
    if (type == 6 && payload.front() != 0xa5)
        return {MhasStatus::error, 0, "invalid MHAS sync word"};
    if ((type == 7 || type == 14) && !valid_control_field(packet_type, payload))
        return {MhasStatus::error, 0, "MHAS control field does not match packet length"};
    return {MhasStatus::packet_ready, header + payload.size(), {}, {packet_type, label, header, payload}};
}

} // namespace ooa
