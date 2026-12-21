// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <array>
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
    unsigned zone_mask{}; // Table 104 zone constraint code.
    bool elevation{true}, snap{};
    double divergence{}; // Tables 109–111, before snap or room-boundary limiting.
};

// A-JOC may reference the current AU's downmix timing in the upmix.
struct OamdSchedule {
    struct Time { unsigned sample, ramp; };
    std::array<Time, 7> times{};
    unsigned count{};
};

// One non-alternative group of dynamic objects. The clock
// is the output PCM clock for this AU. Updates are ordered by sample,
// then signal index. A global I-frame needs an update per object.
class OamdState {
public:
    // Opt in only for consumers that receive the zone and snap properties.
    void set_bind_zones(bool enabled) noexcept { bind_zones_ = enabled; }
    void set_bind_divergence(bool enabled) noexcept { bind_divergence_ = enabled; }
    [[nodiscard]] std::vector<ObjectUpdate> decode(std::span<const std::uint8_t> data, unsigned objects,
                                                   bool independent, unsigned frame_samples, bool iframe_global);
    // Consume the core portion, preserving its own predictors. Only the
    // timing of this AU can be shared with the full reconstruction.
    [[nodiscard]] std::vector<ObjectUpdate> decode_downmix(BitReader& bits, unsigned objects, bool independent,
                                                          unsigned frame_samples, bool iframe_global, bool lfe_first,
                                                          OamdSchedule& schedule);
    // Start at b_umx_timing in the full decode portion of audio_data_ajoc().
    [[nodiscard]] std::vector<ObjectUpdate> decode_upmix(BitReader& bits, unsigned objects,
                                                        bool independent, unsigned frame_samples,
                                                        bool iframe_global, bool lfe_first,
                                                        const OamdSchedule* inherit = nullptr);

private:
    enum class Source { separate, downmix, upmix };
    std::vector<ObjectUpdate> decode_blocks(BitReader& bits, unsigned objects, bool independent,
                                           const OamdSchedule& schedule, bool iframe_global,
                                           Source source, bool lfe_first);
    std::vector<ObjectUpdate> previous_;
    bool bind_zones_{};
    bool bind_divergence_{};
};

} // namespace ooa::ac4
