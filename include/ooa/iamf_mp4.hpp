// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/cpp_export.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ooa {

// IAMF tracks of an ISO base media file (IAMF v2.0.0 section 6): the
// descriptors of each track's IAConfigurationBox ('iacb') and its samples,
// each one temporal unit without a temporal delimiter. Descriptors followed by
// the bytes of consecutive samples form an IA sequence for IamfReader. Trimming
// stays in the Audio Frame OBUs, which IamfReader applies; the edit list and
// the 'roll' sample group are reported as written.
enum class IamfMp4Status : std::uint8_t { ok, not_mp4, no_iamf_track, invalid_data, unsupported, read_error };

struct IamfMp4Sample {
    std::uint64_t offset{};      // In the file.
    std::uint32_t size{};
    std::uint32_t duration{};    // Track timescale; trimmed-at-end samples excluded (section 6.2.2).
    std::uint64_t decode_time{}; // Track timescale. IAMF tracks have no composition offsets.
};

struct IamfMp4Edit {
    std::uint64_t segment_duration{}; // Movie timescale.
    std::int64_t media_time{};        // Track timescale; -1 marks an empty edit.
};

struct IamfMp4Track {
    std::uint32_t index{};           // Position among all tracks of the file, in 'moov' order.
    std::uint32_t track_id{};
    std::uint32_t timescale{};       // 'mdhd'
    std::vector<std::uint8_t> descriptors; // configOBUs
    std::uint64_t descriptors_offset{};    // Of configOBUs in the file.
    std::vector<IamfMp4Sample> samples;
    std::vector<IamfMp4Edit> edits;
    std::optional<std::int16_t> roll_distance; // 'roll' sample group, in samples (one sample is one frame).
    bool fragmented{};               // Samples from movie fragments.
};

struct IamfMp4Limits {
    std::uint64_t max_box_bytes{64u << 20}; // 'moov' and each 'moof', read into memory.
    std::uint64_t max_samples{1u << 26};    // Per track.
    std::uint32_t max_depth{12};
};

struct IamfMp4File {
    IamfMp4Status status{};
    std::uint32_t movie_timescale{};  // 'mvhd'
    std::uint32_t track_count{};      // All tracks, whatever their sample entries.
    std::vector<IamfMp4Track> tracks; // IAMF tracks only.
    bool iamf_entry_seen{};           // An 'iamf' sample entry exists, usable or not.
    std::uint64_t error_offset{};
    std::string message;
};

// read(offset, out) fills out with the file bytes at offset, or returns false.
using IamfMp4ReadAt = std::function<bool(std::uint64_t offset, std::span<std::uint8_t> out)>;

// Parses the box structure and the IAMF tracks' sample tables; sample payloads
// are not read. Other tracks are counted but not parsed.
[[nodiscard]] OOA_CPP_PUBLIC IamfMp4File read_iamf_mp4(std::uint64_t file_size, const IamfMp4ReadAt& read,
                                                      const IamfMp4Limits& limits = {});

// To decode from sample `target` onward, start at the sample |roll_distance|
// frames earlier (IAMF section 3.5, audio_roll_distance) and discard the frames
// before `target`.
[[nodiscard]] OOA_CPP_PUBLIC std::size_t iamf_mp4_preroll_start(std::size_t target,
                                                               std::int16_t roll_distance) noexcept;

} // namespace ooa
