// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

namespace dts { struct ObjectChunk; }

// Table 7-32 uses a width function with an unspecified power-of-two
// boundary. An explicit convention applies to every sync interval.
enum class DtsUhdIndexWidth { automatic, last_index, count };

struct DtsUhdPoint {
    unsigned tick_offset{}; // Frame-relative, in steps of 512 clock ticks.
    double azimuth_degrees{}, elevation_degrees{}; // Right and up are positive.
    double radius{1.0}; // Normalized to the reference sphere.
    double gain{1.0};   // Linear object gain, before rendering.
    bool active{true};  // This slot belongs to the current set of positions.
};

// Zero-based indices. Type 6 advances the waveform with each source.
// Type 7 carries distinct source indices sharing one waveform.
struct DtsUhdSource {
    unsigned object_id{}, source_index{};
    unsigned audio_chunk_index{}, waveform_index{};
    bool active{}; // Effective object activity after applying group masks.
    // One entry per sampling period, including inactive periods. A returning
    // source inherits the position parameters of its original index.
    std::vector<DtsUhdPoint> points{};
    std::optional<unsigned> smoothing_code{}; // nullopt: preset. 0: no smoothing.
    unsigned presentation_index{}; // Wire index of the owning metadata chunk.
};

struct DtsUhdGroup {
    unsigned id{};
    bool fixed{}, default_active{}, active{};
    std::uint32_t mask{};
    std::vector<unsigned> members{};
    unsigned presentation_index{};
};

// Table 7-5, in wire order for 11, 7, 5 and 2 full-bandwidth channels.
// The raw five-bit codes have no assumed dB offset.
using DtsUhdScaleCodes = std::array<std::optional<unsigned>, 4>;

struct DtsUhdObjectFrame {
    std::string_view error{};
    unsigned duration_ticks{};
    std::vector<DtsUhdSource> sources{};
    std::vector<DtsUhdGroup> groups{};
    std::optional<DtsUhdScaleCodes> presentation_scale{};
    DtsUhdIndexWidth index_width{}; // Selected or uniquely resolved in this sync interval.
    explicit operator bool() const noexcept { return error.empty() && duration_ticks != 0; }
};

// One prediction history per presentation. The standalone parser reads
// a single selectable presentation at wire index 0. Times are in
// FTOC clock ticks. Supply the 0x01 chunk with ID and without its verified CRC.
// A predictive frame may omit the entire chunk (an empty span) when
// every object and group is static. An empty selection uses the stream
// defaults. Otherwise the selected IDs seed activity before group expansion.
class DtsUhdObjects {
public:
    DtsUhdObjects();
    explicit DtsUhdObjects(std::bitset<256> selected, DtsUhdIndexWidth width = DtsUhdIndexWidth::automatic);
    DtsUhdObjects(const DtsUhdObjects&);
    ~DtsUhdObjects();
    DtsUhdObjects(DtsUhdObjects&&) noexcept;
    DtsUhdObjects& operator=(DtsUhdObjects&&) noexcept;

    [[nodiscard]] DtsUhdObjectFrame parse(std::span<const std::uint8_t> metadata,
                                          bool sync_frame, unsigned duration_ticks);
    // An error or discontinuity requires a fresh sync frame.
    void reset() noexcept;

private:
    friend class DtsUhdSceneDecoder;
    DtsUhdObjectFrame parse_chunks(std::span<dts::ObjectChunk> chunks, bool sync, unsigned ticks,
                                   bool selectable, std::optional<std::uint32_t> object_mask, bool emit);
    DtsUhdObjectFrame decode_chunks(std::span<const dts::ObjectChunk> chunks, bool sync, unsigned ticks,
                                   bool selectable, std::optional<std::uint32_t> object_mask, bool emit);

    struct State;
    std::bitset<256> selected_;
    std::bitset<256> skipped_; // IDs with unavailable prediction history until the next sync.
    DtsUhdIndexWidth width_{};
    std::unique_ptr<State> state_;
};

} // namespace ooa
