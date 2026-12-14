// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace ooa {

// Declarations from FBA major sync, independent of any decoded signals or metadata.
struct TruehdPresentations {
    unsigned sample_rate{}, samples_per_unit{};
    unsigned substreams{};
    std::array<unsigned, 4> masks{}; // Physical substream bits. Zero means absent.
    std::vector<OamdSlot> fourth;
};

struct TruehdUnit {
    std::size_t byte_count{};
    bool major{};
    std::uint16_t input_timing{}; // FIFO clock, modulo 65536.
    std::uint64_t output_sample{}; // First restart clock plus nominal AU advances.
    std::array<std::span<const std::uint8_t>, 4> segments{}; // Excludes parity and CRC.
    std::span<const std::uint8_t> extra_data{}; // Non-padding extension, including its envelope.
};

enum class TruehdStatus { need_input, unit_ready, end, error };

struct TruehdResult {
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{}; // Start of current AU.
    std::string_view error{};
    TruehdUnit unit{};
};

// Serial, aligned FBA inspection at one sample rate. Resubmit any unconsumed suffix.
// Only unit_ready yields a unit. Views borrow this probe until the next push or reset.
class TruehdProbe {
  public:
    [[nodiscard]] TruehdResult push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdResult finish() noexcept;
    [[nodiscard]] const TruehdPresentations& presentations() const noexcept { return presentations_; }
    void reset() noexcept;

  private:
    std::array<std::uint8_t, 4095 * 2> buffer_{};
    std::size_t buffered_{};
    std::uint64_t offset_{}, next_sample_{};
    TruehdPresentations presentations_;
    std::string_view error_;
    bool closed_{};
};

} // namespace ooa
