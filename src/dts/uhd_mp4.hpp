// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "uhd_config.hpp"

#include <functional>
#include <string>
#include <vector>

namespace ooa::dts {

// §6.4.4. The FTOC length code adds the capacities of all lower tiers.
inline constexpr std::size_t max_uhd_ftoc_bytes = 32 + 256 + 1024 + 4096;

struct Mp4Sample {
    std::uint64_t offset;
    std::uint32_t size, duration;
    std::uint64_t decode_time;
    std::uint32_t entry;
    bool sync{true};
};

struct Mp4Edit {
    std::uint64_t segment_duration;
    std::int64_t media_time;
};

struct Mp4Track {
    std::uint32_t index{}, track_id{}, timescale{};
    std::vector<UhdConfig> entries;
    std::vector<Mp4Sample> samples;
    std::vector<Mp4Edit> edits;
    bool fragmented{};
    bool full_channel{}; // Decoder selection only. Transport frames its own payloads.
};

struct Mp4Result {
    enum class Status { ok, not_mp4, invalid_data, unsupported, read_error };
    Status status{};
    std::uint64_t error_offset{};
    std::string message;
};

struct Mp4Summary : Mp4Result {
    std::uint32_t index{}, track_id{};
    std::string handler;
    std::vector<std::string> sample_entries;
    bool uhd{};
    unsigned profile{}, sample_rate{}, waveforms{}, presentations{}; // Signalling, including unsupported presentations.
    unsigned representation{}; // Table B-8, as signalled for the default presentation.
    std::uint32_t channel_mask{}; // Table B-5, one bit per declared speaker.
};

struct Mp4File : Mp4Result {
    std::uint32_t movie_timescale{}, track_count{};
    std::vector<Mp4Summary> all_tracks;
    std::vector<Mp4Track> tracks;
    bool uhd_entry_seen{};
};

enum class UhdTrackType { objects, ace, automatic, transport };

// Keep other tracks visible in all_tracks. Decoder selection may inspect
// the first sync FTOC. The caller verifies each complete access unit.
Mp4File read_uhd_mp4(std::uint64_t size,
                     const std::function<bool(std::uint64_t, std::span<std::uint8_t>)>& read,
                     UhdTrackType type = UhdTrackType::objects);

} // namespace ooa::dts
