// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/coded_audio_track.hpp"

#include <ooa/mpegh_stream.hpp>

namespace ooa::mpegh {

using mp4::ReadAt;
using Mp4Result = mp4::AudioResult;
using Mp4Sample = mp4::AudioSample;

// mhm1 carries the active configuration in-band. mha1 uses the raw
// configuration in mhaC, parsed only for the selected track.
struct Mp4Config {
    std::optional<unsigned> profile_level, reference_layout;
    std::uint64_t config_file_offset{};
    std::size_t raw_config_bytes{}; // Nonzero only for mha1.
};
using Mp4Track = mp4::AudioTrack<Mp4Config>;

struct Mp4Summary : mp4::AudioSummary {
    bool mpegh{};
};

struct Mp4File : mp4::AudioFile<Mp4Track, Mp4Summary> {
    bool mpegh_entry_seen{};
};

[[nodiscard]] Mp4File read_mp4(std::uint64_t size, const ReadAt& read);

// Read one track in coded order. Packet payloads borrow the current sample
// until the next call. Stop on error, including a partial or malformed AU.
class SampleReader {
    std::vector<std::uint8_t> bytes_;
    MpeghStream stream_;

public:
    SampleReader() = default;
    SampleReader(const SampleReader&) = delete;
    SampleReader& operator=(const SampleReader&) = delete;

    struct Item {
        std::uint64_t offset; // Header offset in the concatenated MHAS stream.
        MhasPacket packet;
        MpeghEvent event;
    };
    std::vector<Item> packets;

    [[nodiscard]] Mp4Result read_sample(const Mp4Sample& sample, const ReadAt& read, std::uint64_t offset);
};

} // namespace ooa::mpegh
