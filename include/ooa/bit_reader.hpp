#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace ooa {

// Bit offsets are MSB-first and relative to the borrowed byte span.
struct BitRange {
    std::span<const std::uint8_t> bytes{};
    std::size_t start_bit{};
    std::size_t bit_count{};
};

// Non-owning, MSB-first reader. The input must outlive the reader.
class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] static std::optional<BitReader> from_range(BitRange range) noexcept;

    // Reads 0..64 bits. Failure leaves both the cursor and value unchanged.
    [[nodiscard]] bool read(unsigned bit_count, std::uint64_t& value) noexcept;
    [[nodiscard]] bool skip(std::size_t bit_count) noexcept;
    // Bounds the next bit_count bits. Failure preserves the existing boundary.
    [[nodiscard]] bool limit(std::size_t bit_count) noexcept;
    [[nodiscard]] bool align_to_byte() noexcept;
    [[nodiscard]] std::size_t position() const noexcept;
    [[nodiscard]] std::size_t remaining_bits() const noexcept;

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_{};
    std::size_t end_{};
};

} // namespace ooa
