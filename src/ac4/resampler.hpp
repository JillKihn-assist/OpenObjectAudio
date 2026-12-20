// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "frame_clock.hpp"

#include <span>
#include <vector>

namespace ooa::ac4 {

// Worker-side conversion of interleaved mono or stereo blocks to 48 kHz
// for frame_rate_index 0..12. Index 13 already uses the external clock.
class Resampler {
public:
    Resampler(unsigned frame_rate_index, unsigned channels);

    // The centred FIR needs 64 input samples of lookahead. Each push
    // returns the previous interval, keeping its original sample times.
    // A splice isolates the two signals on both sides of the boundary.
    [[nodiscard]] std::vector<float> push(std::span<const float> interleaved,
                                          FrameClock::Interval interval, bool splice);
    // Return the last interval with silence outside the signal support.
    [[nodiscard]] std::vector<float> finish();

private:
    struct Bank;
    const Bank* bank_;
    unsigned block_, channels_;
    unsigned pending_{}, remainder_{};
    std::vector<float> buffer_; // History, pending block, lookahead.

    std::vector<float> emit(std::span<const float> next);
};

} // namespace ooa::ac4
