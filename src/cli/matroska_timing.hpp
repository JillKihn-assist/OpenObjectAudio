// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../container/reader.hpp"
#include "../container/sample_time.hpp"
#include <cstdint>
#include <numeric>
#include <stdexcept>

namespace cli {

// Reader stores exact nanosecond PTS. Packet reports retain the segment
// tick and round CodecDelay once. PCM cropping uses the original delay.
class MatroskaClock {
    int64_t scale_, delay_, delay_ticks_;
    ooa::time::Base base_;

  public:
    MatroskaClock(uint64_t scale_ns, uint64_t delay_ns)
        : scale_(static_cast<int64_t>(scale_ns)), delay_(static_cast<int64_t>(delay_ns)),
          delay_ticks_(ooa::time::rescale(delay_, 1, scale_, ooa::time::Round::nearest)) {
        constexpr int64_t ns = 1'000'000'000;
        const auto factor = std::gcd(scale_, ns);
        if (scale_ / factor > INT32_MAX)
            throw ooa::container::ReadError(ooa::container::Status::unsupported,
                                            "Matroska timestamp scale out of range");
        base_ = {static_cast<int32_t>(scale_ / factor), static_cast<int32_t>(ns / factor)};
    }

    ooa::time::Base base() const { return base_; }
    int64_t pts(int64_t ns) const { return (ns + delay_) / scale_ - delay_ticks_; }

    struct LaceTime {
        std::optional<int64_t> pts;
        uint64_t duration;
    };

    // BlockDuration covers the entire Block, DefaultDuration a single
    // lace. Packet reports use cumulative boundaries on the segment grid.
    LaceTime lace_time(const ooa::container::AudioTrack &track, std::size_t index) const {
        const auto lace = track.packets[index].lace_index;
        const auto &block = track.packets[index - lace];
        const auto count = block.lace_count;
        auto ticks = block.duration / static_cast<uint64_t>(scale_);
        if (!ticks && track.default_duration_ns) {
            const auto ns = static_cast<int64_t>(track.default_duration_ns);
            const auto total = ooa::time::rescale(ns, count, scale_, ooa::time::Round::down);
            if (total < 0) throw std::runtime_error("Matroska lace duration out of range");
            ticks = static_cast<uint64_t>(total);
        }
        if (lace && !ticks) return {};
        const auto at = [&](unsigned i) { return ticks / count * i + ticks % count * i / count; };
        const auto start = at(lace);
        const auto stamp = pts(*block.pts);
        if (start > INT64_MAX || stamp > INT64_MAX - static_cast<int64_t>(start))
            throw std::runtime_error("Matroska lace timestamp out of range");
        return {stamp + static_cast<int64_t>(start), at(lace + 1) - start};
    }
};

} // namespace cli
