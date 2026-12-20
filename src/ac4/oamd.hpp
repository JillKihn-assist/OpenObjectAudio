// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

struct ObjectUpdate {
    unsigned signal_index{}, sample_offset{}, ramp_samples{};
    bool active{};
    double gain{}, priority{}; // Linear amplitude and normalized priority.
    double x{}, y{}, z{}; // Left to right, front to back, floor to ceiling.
};

// One non-alternative group of directly coded dynamic objects, without LFE.
// Input is the entire separate oamd_substream. The clock is the output PCM
// clock for this input AU. The OAMD independence flag governs delta coding,
// while the global I-frame flag requires at least one update per object.
// Updates are ordered by sample, then signal index.
class OamdState {
public:
    [[nodiscard]] std::vector<ObjectUpdate> decode(std::span<const std::uint8_t> data, unsigned objects,
                                                   bool independent, unsigned frame_samples, bool iframe_global);

private:
    std::vector<ObjectUpdate> previous_;
};

} // namespace ooa::ac4
