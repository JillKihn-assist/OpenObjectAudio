#include <ooa/bit_reader.hpp>

namespace ooa {

BitReader::BitReader(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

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

bool BitReader::align_to_byte() noexcept {
    return skip((8 - position_ % 8) % 8);
}

std::size_t BitReader::position() const noexcept { return position_; }
std::size_t BitReader::remaining_bits() const noexcept { return bytes_.size() * 8 - position_; }

} // namespace ooa
