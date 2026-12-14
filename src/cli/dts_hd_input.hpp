// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4_edits.hpp"
#include "timed_audio.hpp"

#include <vector>

namespace cli {

// The demuxer counts complete AUs before distributing Matroska padding.
// The scene reader consumes one AU at a time, keeping the packet location
// separate from the byte-stream and PCM clocks.
class DtsHdInput {
  public:
    DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream);
    std::span<const uint8_t> next();
    const TimedAudioInput &container() const { return input_; }
    std::span<const uint8_t> packet() const { return packet_; }
    uint64_t packet_count() const { return packets_; }
    size_t packet_offset() const { return offset_; }
    uint64_t source_offset() const;
    unsigned compatibility_channels() const;
    const std::vector<Window> &windows() const { return windows_; }

  private:
    TimedAudioInput input_;
    std::span<const uint8_t> packet_, remaining_;
    size_t offset_{};
    uint64_t packets_{}, elementary_{};
    int64_t samples_{};
    std::vector<Window> windows_;
};

} // namespace cli
