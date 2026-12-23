// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "timed_audio.hpp"

using TruehdSlice = cli::AudioSlice;

class TruehdContainer : private cli::TimedAudioInput {
  public:
    static bool recognizes(std::istream& input);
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
    using TimedAudioInput::packet_position;
    using TimedAudioInput::media_position;
    using TimedAudioInput::packet_samples;
    using TimedAudioInput::replay_starts;
    using TimedAudioInput::pass_done;
    using TimedAudioInput::replay;
    using TimedAudioInput::next;
    using TimedAudioInput::take;
};
