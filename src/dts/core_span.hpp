// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"

#include <utility>
#include <vector>

namespace ooa::dts {

// TS 102 114 Table 7-7. Feed one selected physical AU at a time.
// A completed split Core borrows data_ until the next push or reset.
// Checkpoints copy only owned data, never pointers into an earlier AU.
class CoreSpan {
public:
    [[nodiscard]] std::string_view push(DtsAccessUnitResult& part, std::span<const std::uint8_t> au);
    bool pending() const noexcept { return count_ != 0; }
    unsigned count() const noexcept { return count_; }
    const HdLayout& layout() const noexcept { return layout_; }
    bool mapped() const noexcept { return mapped_; }
    std::vector<std::uint8_t> take_bytes() noexcept { return std::move(data_); }
    void reset() noexcept { *this = {}; }

private:
    unsigned count_{}, distance_{}, id_{}, components_{};
    HdLayout layout_{};
    bool mapped_{};
    std::vector<std::uint8_t> data_;
};

} // namespace ooa::dts
