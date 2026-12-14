// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <utility>

struct TruehdSlice {
    unsigned frames;
    bool keep;
};

class TruehdContainer {
  public:
    static bool recognizes(std::istream& input);
    TruehdContainer(const char* path, std::optional<unsigned> stream_index,
                    std::optional<unsigned> segment = {});
    ~TruehdContainer();
    unsigned stream_index() const;
    bool matroska() const;
    // For an explicitly selected Matroska segment, available after the first next().
    std::optional<std::int64_t> segment_pts() const;
    std::pair<int, int> time_base() const;
    // Physical start of the current MP4 sample or Matroska Block. All laces
    // of one Block share this position.
    std::int64_t packet_position() const;

    // The bytes belong to the demuxer until the next read. An empty span is EOF.
    std::span<const std::uint8_t> next();
    // Consume one run of the delay-compensated PCM, before any user range.
    // Packet cuts remain queued through the final headphone filter drain.
    TruehdSlice take(unsigned frames);

  private:
    struct State;
    std::unique_ptr<State> state_;
};
