// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

struct DtsUhdPoint {
    unsigned tick_offset{}; // Frame-relative, in steps of 512 clock ticks.
    double azimuth_degrees{}, elevation_degrees{}; // Right and up are positive.
    double radius{1.0}; // Normalized to the reference sphere.
    double gain{1.0};   // Linear object gain, before rendering.
};

// Zero-based indices. Type 6 advances the waveform with each source.
// Type 7 carries distinct source indices sharing one waveform.
struct DtsUhdSource {
    unsigned object_id{}, source_index{};
    unsigned audio_chunk_index{}, waveform_index{};
    bool active{};
    std::vector<DtsUhdPoint> points{}; // Complete state at each sampling point.
    std::optional<unsigned> smoothing_code{}; // nullopt: preset. 0: no smoothing.
};

struct DtsUhdObjectFrame {
    std::string_view error{};
    unsigned duration_ticks{};
    std::vector<DtsUhdSource> sources{};
    explicit operator bool() const noexcept { return error.empty() && duration_ticks != 0; }
};

// Serial worker for a single selectable XLL presentation. Times are in
// FTOC clock ticks. Supply the 0x01 chunk with ID and without its verified CRC.
// A predictive frame may omit the entire chunk (an empty span) when
// every object is static.
class DtsUhdObjects {
public:
    DtsUhdObjects();
    DtsUhdObjects(const DtsUhdObjects&);
    ~DtsUhdObjects();
    DtsUhdObjects(DtsUhdObjects&&) noexcept;
    DtsUhdObjects& operator=(DtsUhdObjects&&) noexcept;

    [[nodiscard]] DtsUhdObjectFrame parse(std::span<const std::uint8_t> metadata,
                                          bool sync_frame, unsigned duration_ticks);
    // An error or discontinuity requires a fresh sync frame.
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa
