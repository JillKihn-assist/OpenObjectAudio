// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ace_bits.hpp"

#include <array>
#include <random>

namespace ooa::dts::ace {

struct LfeState {
    std::array<double, 16> pending{};
    std::minstd_rand noise{};
};

// One Profile 2 LFE payload. The following frame supplies lookahead for the
// preceding frame, just as for the full-band channels. The caller discards
// the first output and flushes the final pending frame once at end of input.
void decode_lfe(Bits& bits, LfeState& state, std::span<float, 1024> output, bool predictive);
void flush_lfe(const LfeState& state, std::span<float, 1024> output);

} // namespace ooa::dts::ace
