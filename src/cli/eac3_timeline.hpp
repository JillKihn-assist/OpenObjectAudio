// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/audio_file.hpp"
#include "../container/pcm_edits.hpp"
#include "../container/sample_time.hpp"
#include <array>

namespace cli {

// Indexed media is contiguous. The final stts entry or mdhd may end
// inside the last six-block access unit.
inline uint64_t eac3_media_duration(const ooa::container::AudioTrack &track) {
    const auto &packets = track.packets;
    const auto duration = static_cast<uint64_t>(*packets.back().pts - *packets.front().pts) + packets.back().duration;
    return track.media_duration ? std::min(duration, track.media_duration) : duration;
}

inline ooa::mp4::PcmTimeline eac3_timeline(const ooa::container::AudioTrack &track, uint32_t movie_timescale) {
    const auto &packets = track.packets;
    const auto origin = static_cast<uint64_t>(*packets.front().pts);
    const auto duration = eac3_media_duration(track);
    const auto coded = static_cast<int64_t>(packets.size()) * 1536;
    // The last packet boundary may round down by less than one media
    // tick. Only an earlier endpoint trims the coded PCM.
    const auto floor = ooa::time::rescale(coded, track.timescale, track.sample_rate, ooa::time::Round::down);
    const auto ticks = static_cast<int64_t>(duration);
    const auto frames = ticks < floor
        ? ooa::time::rescale(ticks, track.sample_rate, track.timescale, ooa::time::Round::up) : coded;
    struct Span { uint64_t decode_time, duration; };
    struct Track {
        std::array<Span, 1> samples;
        const std::vector<ooa::container::Edit> &edits;
        uint32_t timescale;
        bool fragmented;
    };
    Track media{{Span{origin, duration}}, track.edits, track.timescale, track.fragmented};
    return {media, movie_timescale, track.sample_rate, frames};
}

} // namespace cli
