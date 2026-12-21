// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/coded_audio_track.hpp"

#include <ooa/ac4_probe.hpp>

#include <optional>
#include <vector>

namespace ooa::ac4 {

using mp4::ReadAt;
using Mp4Result = mp4::AudioResult;
using Mp4Sample = mp4::AudioSample;
using Mp4Edit = mp4::AudioEdit;

struct Mp4Config {
    struct Clock {
        std::optional<unsigned> id;
        unsigned factor{}, fraction{};
    };
    unsigned dsi_version{}, bitstream_version{}, sample_rate{}, frame_rate_index{}, presentations{};
    std::vector<Clock> v1_clocks; // Sorted by effective presentation ID.
};

using Mp4Track = mp4::AudioTrack<Mp4Config>;

struct Mp4Summary : mp4::AudioSummary {
    bool ac4{};
};

struct Mp4File : mp4::AudioFile<Mp4Track, Mp4Summary> {
    bool ac4_entry_seen{};
};

// Index in coded order. Per-track errors remain in all_tracks.
[[nodiscard]] Mp4File read_mp4(std::uint64_t size, const ReadAt& read);

// Pass a sample from the indexed track. On success framed holds one AC40
// sync frame. Detailed inspection also resolves its substream directory.
[[nodiscard]] Mp4Result read_sample(const Mp4Track& track, const Mp4Sample& sample,
                                    const ReadAt& read, std::vector<std::uint8_t>& framed,
                                    Ac4Inspection& info, bool detailed);

} // namespace ooa::ac4
