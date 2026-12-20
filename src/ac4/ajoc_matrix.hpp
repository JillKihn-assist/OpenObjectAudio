// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <array>
#include <optional>
#include <vector>

namespace ooa::ac4 {

inline constexpr unsigned ajoc_channels = 5; // SIMPLE order L, R, C, Ls, Rs.
inline constexpr unsigned max_ajoc_decorr = 7;
using AjocGains = std::array<double, 64>;
using AjocRow = std::array<AjocGains, ajoc_channels>;
struct AjocMatrix {
    std::vector<AjocRow> dry; // One row per object, including inactive slots.
    std::vector<AjocGains> wet; // Object-major, one entry per decorrelator.
    std::vector<AjocRow> pre; // One input row per decorrelator.
};

struct AjocPoint {
    unsigned start{}, length{}; // First participating slot and ramp duration.
    AjocMatrix matrix;
};
struct AjocLayout {
    unsigned count{};
    std::array<bool, max_ajoc_decorr> enabled{};
    bool operator==(const AjocLayout&) const = default;
};
struct AjocFrame {
    AjocLayout layout;
    std::vector<AjocPoint> points; // Zero points continues the previous ramp.
};

// Differential prediction uses the last coded target, independently of
// how far interpolation towards that target has progressed.
struct AjocState {
    struct Predictor {
        unsigned bands{}; // Inactive rows have no predictor.
        bool coarse{};
        std::array<std::array<int, 23>, ajoc_channels + max_ajoc_decorr> values{};
    };
    std::optional<AjocLayout> layout;
    std::vector<Predictor> previous;

    void reset_prediction() { previous.clear(); }
};

// Reads exactly ajoc() at the current bit position. Clear prediction
// history for an independent substream.
[[nodiscard]] AjocFrame read_ajoc_matrix(BitReader& bits, unsigned upmix, AjocState& state,
                                         bool allow_wet = false, unsigned slots = 32);

} // namespace ooa::ac4
