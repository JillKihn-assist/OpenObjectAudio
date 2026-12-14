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

struct DtsUhdDirectory {
    bool sync_frame{}, interactive_limits{};
    std::size_t frame_bytes{}, ftoc_bytes{};
    unsigned clock_rate{}, frame_duration{}; // Hz and cycles per metadata frame.
    unsigned sample_rate{}, samples{};       // Hz and samples over the same interval.
    std::optional<std::uint64_t> time_code{}; // Raw 36-bit value when transmitted in this frame.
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

// DTS-UHD 2.x, general mix, one selectable presentation, no PBR smoothing.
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
    std::array<std::optional<std::uint8_t>, 256> audio_ids_{};
};

} // namespace ooa
