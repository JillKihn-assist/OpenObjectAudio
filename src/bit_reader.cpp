#include <ooa/bit_reader.hpp>

#include <limits>

namespace ooa {

BitReader::BitReader(std::span<const std::uint8_t> bytes) noexcept
    : bytes_(bytes),
      end_(bytes.size() > std::numeric_limits<std::size_t>::max() / 8
          ? std::numeric_limits<std::size_t>::max()
          : bytes.size() * 8) {}

std::optional<BitReader> BitReader::from_range(BitRange range) noexcept {
    BitReader reader(range.bytes);
    if (range.start_bit > reader.end_ || range.bit_count > reader.end_ - range.start_bit)
        return std::nullopt;
    reader.position_ = range.start_bit;
    reader.end_ = range.start_bit + range.bit_count;
    return reader;
}

bool BitReader::read(unsigned bit_count, std::uint64_t& value) noexcept {
    if (bit_count > 64 || bit_count > remaining_bits())
        return false;

    std::uint64_t result = 0;
    for (unsigned bit = 0; bit < bit_count; ++bit) {
        const auto offset = position_ + bit;
        result = (result << 1) | ((bytes_[offset / 8] >> (7 - offset % 8)) & 1U);
    }
    position_ += bit_count;
    value = result;
    return true;
}

bool BitReader::skip(std::size_t bit_count) noexcept {
    if (bit_count > remaining_bits())
        return false;
    position_ += bit_count;
    return true;
}

bool BitReader::limit(std::size_t bit_count) noexcept {
    if (bit_count > remaining_bits())
        return false;
    end_ = position_ + bit_count;
    return true;
}

bool BitReader::align_to_byte() noexcept {
    return skip((8 - position_ % 8) % 8);
}

std::size_t BitReader::position() const noexcept { return position_; }
std::size_t BitReader::remaining_bits() const noexcept { return end_ - position_; }

} // namespace ooa
