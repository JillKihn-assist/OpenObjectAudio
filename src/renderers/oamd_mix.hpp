// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "oamd_gains.hpp"

#include <algorithm>

namespace ooa::oamd_render {
// All slots in an OAMD update share the same activation and duration.
// The matrix rows stay in native slot order across every slice of the epoch.
struct Ramp {
    Matrix start, target;
    unsigned length{}, phase{}; // D+1 and the number of already consumed samples.
    bool has_event{};

    Matrix last() const {
        if (phase == length) return target;
        const float p = static_cast<float>(phase) * (1.0f / length);
        Matrix gains = start;
        for (std::size_t i = 0; i < gains.size(); ++i)
            for (std::size_t ch = 0; ch < gains[i].size(); ++ch)
                gains[i][ch] = (1 - p) * start[i][ch] + p * target[i][ch];
        return gains;
    }
    void apply(Matrix next, unsigned duration, OamdColdStart policy) {
        if (!has_event && policy == OamdColdStart::first_target) duration = 0;
        if (duration) start = last();
        target = std::move(next);
        length = duration + 1;
        phase = duration ? 0 : length;
        has_event = true;
    }
    void advance(long begin, long end) {
        if (begin < end) phase += static_cast<unsigned>(std::min<long>(end - begin, length - phase));
    }
};

// Offsets are relative to the input and output planes. Accumulates into outputs.
void mix(const float* const* inputs, float* const* outputs, long begin, long end,
         unsigned length, unsigned phase, const Matrix& start, const Matrix& target) noexcept;
} // namespace ooa::oamd_render
