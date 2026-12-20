// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace ooa {

enum class MhasStatus { need_input, packet_ready, end, error };

struct MhasPacket {
    std::uint16_t type{}; // MHASPacketType, including unrecognised values.
    std::uint64_t label{}; // escapedValue(2, 8, 32) can exceed UINT32_MAX.
    std::size_t header_bytes{};
    std::span<const std::uint8_t> payload{}; // Borrows the input.
};

struct MhasResult {
    MhasStatus status{};
    std::size_t consumed_bytes{};
    std::string_view error{};
    MhasPacket packet{};
    std::size_t required_bytes{}; // Next prefix size on need_input, including the MHAS header.
};

// Start at a known MHAS packet boundary. Only packet_ready consumes bytes.
// Resubmit the entire prefix on need_input. Empty final input yields end.
// Configuration, scene and coded audio payloads remain opaque.
[[nodiscard]] MhasResult probe_mhas_packet(std::span<const std::uint8_t> bytes,
                                          bool at_end = false) noexcept;

} // namespace ooa
