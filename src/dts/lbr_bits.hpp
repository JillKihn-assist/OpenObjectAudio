// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa_dts_lbr.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace ooa::dts::lbr {

using Bytes = std::span<const std::uint8_t>;
using Chunks = std::array<Bytes, 128>;

// LBR audio fields are packed least significant bit first inside a
// length-delimited chunk. The surrounding ExSS uses the MSB-first reader.
class Bits {
public:
    explicit Bits(Bytes data) noexcept : data_(data) {}

    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() * 8 - pos_; }
    void align() noexcept { pos_ = (pos_ + 7) & ~std::size_t{7}; }

    unsigned read(unsigned width) {
        if (width > 32 || remaining() < width) throw std::string_view("truncated_dts_lbr_data");
        unsigned value{};
        for (unsigned filled = 0; filled < width;) {
            const auto shift = static_cast<unsigned>(pos_ % 8);
            const auto take = std::min(8u - shift, width - filled);
            const auto part = (data_[pos_ / 8] >> shift) & ((1u << take) - 1);
            value |= part << filled;
            pos_ += take;
            filled += take;
        }
        return value;
    }

    // Direct/escape pairs for phase, tonal distance and residual grids
    // use widths 1..8, unlike the printed 4..11 in Table 9-18.
    unsigned escape() { return read(read(3) + 1); }

    // Table 9-18. The generator verifies all paths through the fixed
    // index-hopping tables. A zero leaf carries an explicit value.
    unsigned variable(tables::Codebook book) {
        unsigned index = 1;
        while (book[index].a != 0xff)
            index += read(1) ? book[index].b : book[index].a;
        const auto code = book[index].b;
        return code ? code - 1u : escape();
    }

private:
    Bytes data_;
    std::size_t pos_{};
};

} // namespace ooa::dts::lbr
