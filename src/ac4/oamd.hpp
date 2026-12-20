// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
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

// One non-alternative group of dynamic objects. The clock
// is the output PCM clock for this AU. Updates are ordered by sample,
// then signal index. A global I-frame needs an update per object.
class OamdState {
public:
    [[nodiscard]] std::vector<ObjectUpdate> decode(std::span<const std::uint8_t> data, unsigned objects,
                                                   bool independent, unsigned frame_samples, bool iframe_global);
    // Start at b_umx_timing in the full decode portion of audio_data_ajoc().
    [[nodiscard]] std::vector<ObjectUpdate> decode_upmix(BitReader& bits, unsigned objects,
                                                        bool independent, unsigned frame_samples,
                                                        bool iframe_global, bool lfe_first);

private:
    enum class Source { separate, upmix, upmix_lfe_first };
    std::vector<ObjectUpdate> decode_timed(BitReader& bits, unsigned objects, bool independent,
                                          unsigned frame_samples, bool iframe_global, Source source);
    std::vector<ObjectUpdate> previous_;
};

} // namespace ooa::ac4
