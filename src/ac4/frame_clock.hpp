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
