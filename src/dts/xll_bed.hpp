// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

// Decode the main XLL speaker feeds before any height or object unfold.
// Static ExSS fields may be inherited. Each AU carries a complete XLL frame.
class XllBedDecoder {
public:
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    void reset() noexcept { layout_ = {}; }

private:
    HdLayout layout_;
};

} // namespace ooa::dts
