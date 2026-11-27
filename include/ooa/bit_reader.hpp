#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ooa {

// Non-owning, MSB-first reader. The input must outlive the reader.
class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> bytes) noexcept;

    // Reads 0..64 bits. Failure leaves both the cursor and value unchanged.
    [[nodiscard]] bool read(unsigned bit_count, std::uint64_t& value) noexcept;
    [[nodiscard]] bool skip(std::size_t bit_count) noexcept;
    [[nodiscard]] bool align_to_byte() noexcept;
    [[nodiscard]] std::size_t position() const noexcept;
    [[nodiscard]] std::size_t remaining_bits() const noexcept;

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_{};
};

} // namespace ooa
