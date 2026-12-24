// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <ooa/bit_reader.hpp>
#include <bit>
#include <initializer_list>
#include <string_view>
#include <cmath>

namespace ooa::dts::ace {
using Bytes = std::span<const std::uint8_t>;

class Bits {
    BitReader reader;
public:
    explicit Bits(Bytes data) : reader(data) {}
    BitReader& cursor() noexcept { return reader; }
    unsigned used() const noexcept { return static_cast<unsigned>(reader.position()); }
    unsigned left() const noexcept { return static_cast<unsigned>(reader.remaining_bits()); }
    bool remaining_nonzero() const;
    unsigned read(unsigned n);
    bool flag() { return read(1) != 0; }
    void skip(unsigned n);
    unsigned unary(unsigned alpha);
    unsigned uniform(unsigned alpha);
    unsigned golomb(unsigned alpha, unsigned k);
    unsigned limited(unsigned alpha, unsigned k, unsigned limit);
    unsigned vlc(std::initializer_list<unsigned> widths, std::initializer_list<unsigned> escapes = {});
    unsigned limits(std::initializer_list<unsigned> widths);
};
inline int negative_rice(unsigned value) {
    return (value & 1) ? -1 - static_cast<int>(value >> 1) : static_cast<int>(value >> 1);
}
inline int positive_rice(unsigned value) { return -negative_rice(value); }
int modular(int value, int low, int high);
unsigned center_map(unsigned alpha, unsigned center, unsigned code);
inline unsigned exp2_q9(unsigned index) {
    return static_cast<unsigned>(std::lround(512 * std::exp2(index / 128.0)));
}
} // namespace ooa::dts::ace
