// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>

namespace ooa::aac {

inline constexpr unsigned long_bins = 1024;
inline constexpr unsigned short_bins = long_bins / 8;
using Spectrum = std::array<double, long_bins>;

// The two-bit window_sequence field encodes the first four values.
// MPEG-H also derives a long transform with two short slopes from its history.
enum class Sequence { only_long = 0, long_start = 1, eight_short = 2, long_stop = 3, stop_start, initial };

constexpr bool short_head(Sequence sequence) noexcept {
    return sequence == Sequence::eight_short || sequence == Sequence::long_stop ||
           sequence == Sequence::stop_start;
}

constexpr bool short_tail(Sequence sequence) noexcept {
    return sequence == Sequence::eight_short || sequence == Sequence::long_start ||
           sequence == Sequence::stop_start;
}

} // namespace ooa::aac
