// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/iec61937.hpp>
#include <ooa/truehd_probe.hpp>

#include <array>

namespace ooa {

struct TruehdMatResult {
    std::string_view error{};
    std::uint64_t byte_offset{}; // Failing AU or end of input.
    std::vector<Iec61937Burst> bursts; // Owned, in transmission order.
};

// Supply one complete FBA access unit per push, starting at a major sync.
// TruehdProbe checks framing. All substreams and extensions travel unchanged.
// The first input_timing anchors the MAT clock. A discontinuity requiring an
// empty period or overlapping earlier data ends the stream with an error.
class TruehdMatPacker {
  public:
    // Emits zero to two complete IEC 61937 periods. Each is 3840 frames of
    // eight 16-bit carrier words at 192 kHz or 176.4 kHz, depending on family.
    [[nodiscard]] TruehdMatResult push(std::span<const std::uint8_t> au);
    // Stuff the unused portion of the final period, preserving every AU.
    // Repeated calls emit nothing. Reset after an error or before a new stream.
    [[nodiscard]] TruehdMatResult finish();
    [[nodiscard]] bool pending() const noexcept { return cursor_ != 0; }
    [[nodiscard]] unsigned source_rate() const noexcept { return probe_.presentations().sample_rate; }
    void reset() noexcept;

  private:
    void emit(TruehdMatResult& result);
    TruehdProbe probe_;
    std::array<std::uint8_t, 61424> payload_{};
    std::size_t cursor_{};
    std::uint16_t last_timing_{};
    std::int32_t clock_{}; // AU start in carrier bytes relative to the open MAT period.
    std::uint64_t error_offset_{};
    std::string_view error_{};
};

} // namespace ooa
