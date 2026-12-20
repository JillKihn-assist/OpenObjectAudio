// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4.hpp"
#include "frame_clock.hpp"

#include <cstdlib>

namespace ooa::ac4 {

// Repeated edits need their destination positions before the first write.
// Only fractional frame rates have a sequence-dependent number of samples.
// Read just the timing prefix there, leaving synthesis on a single pass.
inline std::int64_t movie_samples(const Mp4Track& track, const ReadAt& read) {
    const auto& config = track.entries.front();
    const auto step = track.timescale / config.sample_rate;
    const auto index = config.frame_rate_index;
    if (index != 3 && index != 8 && index != 11)
        return static_cast<std::int64_t>(track.samples.size()) * track.samples.front().duration;
    FrameClock coded;
    std::int64_t total = 0, ticks = 0;
    for (const auto& sample : track.samples) {
        std::array<std::uint8_t, 3> prefix;
        if (sample.size < prefix.size() || !read(sample.offset, prefix))
            throw std::runtime_error("cannot read AC-4 timing at byte " + std::to_string(sample.offset));
        BitReader bits(prefix);
        Ac4Frame frame;
        if (!read_timing(bits, frame).empty() || frame.frame_rate_index != index)
            throw std::runtime_error("invalid AC-4 timing at byte " + std::to_string(sample.offset));
        total += coded.advance(frame).samples;
        ticks += sample.duration;
        if (std::abs(ticks - total * step) > step)
            throw std::runtime_error("AC-4 movie clock diverges from decoded samples at byte " +
                                     std::to_string(sample.offset));
    }
    return total;
}

} // namespace ooa::ac4
