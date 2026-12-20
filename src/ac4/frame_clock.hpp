// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

namespace ooa::ac4 {

// ETSI TS 103 190-2 §5.11 Table 47. Advance once per complete sync
// frame, before any presentation-specific rate conversion. The phase
// for a splice marker follows the last output, including repeated zeros.
class FrameClock {
    unsigned next_{};

public:
    struct Interval { unsigned phase, samples; };

    [[nodiscard]] Interval advance(const Ac4Frame& frame) noexcept {
        const unsigned phase = frame.sequence_counter ? frame.sequence_counter % 5 : next_;
        next_ = (phase + 1) % 5;
        const auto ticks = std::uint64_t{frame.sample_rate} * frame.frame_rate_den;
        const auto boundary = [&](unsigned n) { return n * ticks / frame.frame_rate_num; };
        return {phase, static_cast<unsigned>(boundary(phase + 1) - boundary(phase))};
    }
};

} // namespace ooa::ac4
