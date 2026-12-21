// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>
#include <ooa/bit_reader.hpp>
#include <array>

namespace ooa::ac4 {

// The raw frame prefix through b_iframe_global fits in three bytes,
// including the longest wait_frames branch.
[[nodiscard]] std::string_view read_timing(BitReader& bits, Ac4Frame& frame) noexcept;

// TS 103 190-1 Tables 83 and 84, base-rate transform before resampling.
inline constexpr std::array<unsigned, 14> frame_lengths{
    1920, 1920, 2048, 1536, 1536, 960, 960, 1024, 768, 768, 512, 384, 384, 2048
};

constexpr unsigned internal_samples(unsigned index) noexcept {
    return index < frame_lengths.size() ? frame_lengths[index] : 0;
}

// ETSI TS 103 190-2 §5.11 Table 47. Each transmission frame has its
// own phase, including the fragments of a single codec frame.
class FrameClock {
    unsigned next_{};

public:
    struct Interval {
        unsigned phase, samples; // First transmission phase and total output length.
        unsigned fraction{1}, second_phase{};

        [[nodiscard]] unsigned phase_at(unsigned i) const noexcept {
            // After the second fragment all counters are consecutive.
            // The 1020 -> 1 wrap preserves the five-phase cycle.
            return i ? (second_phase + i - 1) % 5 : phase;
        }
    };

    // §5.1.3 Table 18. The codec index selects the transform and QMF clock.
    [[nodiscard]] static constexpr unsigned audio_rate_index(unsigned index, unsigned fraction) noexcept {
        if (fraction == 1 && index < frame_lengths.size()) return index;
        if (fraction == 2 && index >= 5 && index <= 12) {
            constexpr unsigned half[]{0, 1, 2, 3, 4, 7, 8, 9};
            return half[index - 5];
        }
        if (fraction == 4 && index >= 10 && index <= 12) return index - 8;
        return UINT32_MAX;
    }

    [[nodiscard]] Interval advance(const Ac4Frame& frame, unsigned fraction = 1,
                                   unsigned second_sequence = 0) noexcept {
        // A splice marker inherits the previous phase progression. Its
        // successor may resume at a different phase within this same unit.
        const unsigned phase = frame.sequence_counter ? frame.sequence_counter % 5 : next_;
        Interval result{phase, 0, fraction, second_sequence % 5};
        const auto ticks = std::uint64_t{frame.sample_rate} * frame.frame_rate_den;
        const auto boundary = [&](unsigned n) { return n * ticks / frame.frame_rate_num; };
        for (unsigned i = 0; i < fraction; ++i) {
            const auto p = result.phase_at(i);
            result.samples += static_cast<unsigned>(boundary(p + 1) - boundary(p));
            next_ = (p + 1) % 5;
        }
        return result;
    }
};

} // namespace ooa::ac4
