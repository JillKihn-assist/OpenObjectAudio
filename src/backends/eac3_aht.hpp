// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_bits.hpp"
#include "eac3_regions.hpp"

namespace ooa::eac3 {

// Block zero supplies all six blocks. The other five are consumed in order.
struct AhtState {
    std::array<std::array<std::array<float, 256>, 5>, 7> pending;
};

[[nodiscard]] ParseStatus decode_aht(Bits& bits, const AudioBlock& block, unsigned channel,
                                      AhtState& state, std::array<float, 256>& out) noexcept;

} // namespace ooa::eac3
