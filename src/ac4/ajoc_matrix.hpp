// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <array>
#include <vector>

namespace ooa::ac4 {

// Static 5.0 downmix, in the SIMPLE output order L, R, C, Ls, Rs.
// One matrix row per signalled fullband object, including inactive slots.
using AjocRow = std::array<std::array<double, 64>, 5>;
struct AjocPoint {
    unsigned start{}, length{}; // First participating slot and ramp duration.
    std::vector<AjocRow> rows;
};
struct AjocFrame {
    std::vector<AjocPoint> points; // Zero points continues the previous ramp.
};

// Differential prediction uses the last coded target, independently of
// how far interpolation towards that target has progressed.
struct AjocState {
    struct Predictor {
        unsigned bands{};
        int levels{}; // Inactive rows have no predictor.
        std::array<std::array<int, 23>, 5> values{};
    };
    std::vector<Predictor> previous;
};

// Reads exactly ajoc() at the current bit position. Clear prediction
// history for an independent substream.
[[nodiscard]] AjocFrame read_ajoc_matrix(BitReader& bits, unsigned upmix, AjocState& state);

} // namespace ooa::ac4
