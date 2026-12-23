// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "timed_audio.hpp"

using TruehdSlice = cli::AudioSlice;

class TruehdContainer : private cli::TimedAudioInput {
  public:
    using TimedAudioInput::recognizes;
    TruehdContainer(const std::filesystem::path& path, std::optional<unsigned> stream_index,
                    std::optional<unsigned> segment = {});
    ~TruehdContainer();
    // For an explicitly selected Matroska segment, available after the first next().
    std::optional<std::int64_t> segment_pts() const;

    using TimedAudioInput::stream_index;
    using TimedAudioInput::matroska;
    using TimedAudioInput::time_base;
    // Nominal prefix, before the first next().
    std::uint64_t leading_silence() const;
    // Total before the first take(), trailing silence after the final drain.
    std::uint64_t remaining_silence() const;
    // Media frames of the AUs counted so far, including one whose first
    // bytes are held until a later packet completes it.
    using TimedAudioInput::media_position;
    // Media frames of the AUs returned by next() so far.
    std::int64_t delivered_position() const;
    using TimedAudioInput::replay_starts;
    using TimedAudioInput::pass_done;
    using TimedAudioInput::replay;
    using TimedAudioInput::take;

    // Whole AUs only. An AU split across Matroska frames or MP4 samples is
    // reassembled, and the bytes remain valid until the next call. An empty
    // span is EOF. The sink sees the file offset and size of each demuxed
    // packet in order, for maps from elementary bytes to the file.
    using PacketSink = std::function<void(std::uint64_t file_offset, std::size_t bytes)>;
    std::span<const std::uint8_t> next(const PacketSink& sink = {});

    // The demuxed packet that holds an AU's first byte. packet counts the
    // track's packets from zero, offset is the AU's byte within it.
    struct AuSource {
        std::uint64_t elementary, packet, offset;
        std::int64_t position;
        std::optional<std::int64_t> pts;
    };
    // Opt in before the first next(). source() then returns the record of
    // the AU at an elementary byte, dropping those of earlier AUs.
    void track_sources();
    std::optional<AuSource> source(std::uint64_t elementary);
};
