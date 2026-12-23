// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_regions.hpp"

namespace ooa::eac3 {

// TS 102 366 §E.2.7. One state per full-band channel, after programme gains.
class Transient {
public:
    // One complete syncframe. A false result leaves the input untouched.
    [[nodiscard]] bool process(std::span<float> pcm, std::optional<TransientInfo> event) noexcept;

private:
    struct Correction {
        int begin, end, lag; // Relative to the incoming frame, end excluded.
    };

    // Maximum lag is 256 + (256 + 252). The latest source starts at
    // sample 3072 (end <= 4348, source = end - 1024 - 2*(end % 256)).
    // Each disjoint interval spans at least 1024 samples, so at most
    // four can still have an end after the start of the current frame.
    std::array<float, 764> history_{};
    int available_{};
    std::array<Correction, 4> pending_{};
    std::size_t count_{};
};

} // namespace ooa::eac3
