// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "frame_clock.hpp"

#include <array>
#include <span>
#include <vector>

namespace ooa::ac4 {

// Worker-side conversion of interleaved channels or objects to 48 kHz
// for frame_rate_index 0..12. Index 13 already uses the external clock.
class Resampler {
public:
    static constexpr unsigned radius = 64;
    Resampler(unsigned frame_rate_index, unsigned channels);

    // The centred FIR needs 64 input samples of lookahead. Each push
    // returns the previous interval, keeping its original sample times.
    // A splice isolates the two signals on both sides of the boundary.
    [[nodiscard]] std::vector<float> push(std::span<const float> interleaved,
                                          FrameClock::Interval interval, bool splice);
    // Return the last interval with silence outside the signal support.
    [[nodiscard]] std::vector<float> finish();
    // The QMF bank can supply the FIR's right wing in the same call.
    [[nodiscard]] std::vector<float> convert(std::span<const float> interleaved,
                                             FrameClock::Interval interval, std::span<const float> next);

private:
    struct Bank;
    const Bank* bank_;
    unsigned block_, channels_;
    struct Slice { unsigned position, end; };
    std::array<Slice, 4> slices_{}; // One FIR origin per transmission frame.
    unsigned pending_{};
    std::vector<float> buffer_; // History, pending block, lookahead.

    void stage(std::span<const float> interleaved, FrameClock::Interval interval);
    std::vector<float> emit(std::span<const float> next);
};

} // namespace ooa::ac4
