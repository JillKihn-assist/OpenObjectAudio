// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

namespace ooa::eac3 {

// A truncated field invalidates the rest of this bounded syntax section.
class Bits {
public:
    explicit Bits(BitReader bits) noexcept : bits_(bits) {}

    [[nodiscard]] unsigned read(unsigned width = 1) noexcept {
        std::uint64_t value{};
        valid_ = valid_ && bits_.read(width, value);
        return static_cast<unsigned>(value);
    }

    void skip(std::size_t count) noexcept { valid_ = valid_ && bits_.skip(count); }
    [[nodiscard]] bool ok() const noexcept { return valid_; }
    [[nodiscard]] std::size_t position() const noexcept { return bits_.position(); }

private:
    BitReader bits_;
    bool valid_{true};
};

} // namespace ooa::eac3
