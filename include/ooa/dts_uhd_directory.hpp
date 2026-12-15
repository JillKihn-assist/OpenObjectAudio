// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_probe.hpp>

#include <array>
#include <optional>
#include <vector>

namespace ooa {

struct DtsUhdMetadataChunk {
    std::span<const std::uint8_t> bytes{}; // Starts at the chunk ID, excludes any verified CRC.
    bool crc_present{};
};

struct DtsUhdAudioChunk {
    unsigned index{}; // Logical identifier used by the object metadata.
    unsigned id{};    // Payload type, including IDs inherited in predictive frames.
    std::span<const std::uint8_t> bytes{};
};

struct DtsUhdPresentation {
    bool selectable{};
    // Bit k addresses lower wire index k, excluding this presentation.
    std::uint32_t dependencies{}, explicit_lists{};
    // Indexed by dependent presentation. Bits refer to object packing
    // order in that presentation's metadata for the current frame.
    std::array<std::uint32_t, 32> object_masks{};
};

struct DtsUhdDirectory {
    bool sync_frame{}, interactive_limits{};
    std::size_t frame_bytes{}, ftoc_bytes{};
    unsigned clock_rate{}, frame_duration{}; // Hz and cycles per metadata frame.
    unsigned sample_rate{}, samples{};       // Hz and samples over the same interval.
    std::optional<std::uint64_t> time_code{}; // Raw 36-bit value when transmitted in this frame.
    std::vector<DtsUhdPresentation> presentations; // Wire order, including nonselectable entries.
    // Wire order. All spans borrow the supplied input and outlive neither it nor its contents.
    std::vector<DtsUhdMetadataChunk> metadata;
    std::vector<DtsUhdAudioChunk> audio;
};

struct DtsUhdDirectoryResult {
    DtsProbeStatus status{};
    std::size_t consumed_bytes{}; // One complete frame on frame_ready.
    std::size_t required_bytes{}; // Total prefix to resubmit on need_more.
    std::string_view error{};
    DtsUhdDirectory frame{}; // Valid only on frame_ready.
};

// DTS-UHD 2.x, general mix, 1–32 presentations, no PBR smoothing.
// Supply consecutive frames at known boundaries. The FTOC and any metadata
// CRCs are checked here. Payload interpretation belongs to the chunk decoders.
// After reset, end or error, resume with a sync frame.
class DtsUhdDirectoryProbe {
public:
    [[nodiscard]] DtsUhdDirectoryResult probe_frame(std::span<const std::uint8_t> bytes,
                                                    bool at_end = false);
    void reset() noexcept { *this = {}; }

private:
    bool interactive_limits_{};
    unsigned clock_rate_{}, frame_duration_{}, sample_rate_{};
    std::vector<DtsUhdPresentation> presentations_;
    std::array<std::optional<std::uint8_t>, 256> audio_ids_{};
};

} // namespace ooa
