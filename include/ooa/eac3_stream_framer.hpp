// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/eac3_access_unit.hpp"

#include <array>

namespace ooa {

enum class Eac3FramingStatus { need_input, frame_ready, end, error, invalid_state };

struct Eac3FramingResult {
    Eac3FramingStatus status{Eac3FramingStatus::need_input};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{}; // Frame start since reset, or exact EOF position.
    Eac3Error error{Eac3Error::none};
    Eac3SyncframeView frame{}; // Valid only with frame_ready.
};

// Incremental framing from a known sync boundary. A call accepts at most one
// complete frame; the caller resubmits its unconsumed suffix. Output borrows this
// instance's buffer until the next push, reset, assignment to the instance, or
// destruction. finish preserves it.
// This layer checks frame boundaries; payload validity and AU grouping are separate.
class Eac3StreamFramer {
public:
    [[nodiscard]] Eac3FramingResult push(std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] Eac3FramingResult finish() noexcept;
    void reset() noexcept;

private:
    // E-AC-3 carries up to 2048 words. The longest AC-3 frame is 1920 words.
    std::array<std::uint8_t, 4096> buffer_{};
    std::size_t buffered_{};
    std::size_t required_{6};
    std::uint64_t accepted_{};
    std::uint64_t frame_start_{};
    Eac3SyncframeHeader header_{};
    Eac3Error failure_{Eac3Error::none};
    bool closed_{};
};

} // namespace ooa
