// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace ooa {

enum class Ac4Status { need_input, frame_ready, end, error };

struct Ac4Frame {
    std::size_t byte_count{}; // Sync word, size field, raw frame and optional CRC.
    std::size_t raw_frame_bytes{};
    unsigned bitstream_version{}, sequence_counter{};
    unsigned sample_rate{}; // Base sampling frequency in Hz, before any substream multiplier.
    unsigned frame_rate_index{}, frame_rate_num{}, frame_rate_den{}; // Sync frames per second.
    unsigned presentations{}; // Count signalled in the TOC.
    unsigned payload_base{}; // Bytes from the end of the aligned TOC to substream 0.
    bool iframe_global{};
    bool crc_present{}; // Verified on frame_ready.
};

struct Ac4Result {
    Ac4Status status{};
    std::size_t consumed_bytes{};
    std::size_t required_bytes{}; // Total prefix size to supply next on need_input.
    std::string_view error{};
    Ac4Frame frame{}; // Valid only on frame_ready.
};

// Start at an AC40/AC41 sync word. Only frame_ready consumes bytes.
// Retain the full prefix on need_input. At EOF, resubmit the remaining
// suffix with at_end until end (empty) or error (invalid or incomplete).
// Inspects the common TOC prefix through payload_base. No audio decoding.
[[nodiscard]] Ac4Result probe_ac4_frame(std::span<const std::uint8_t> bytes,
                                        bool at_end = false) noexcept;

} // namespace ooa
