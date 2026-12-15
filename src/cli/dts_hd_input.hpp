// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4_edits.hpp"
#include "timed_audio.hpp"

#include <vector>

namespace cli {

enum class DtsHdKind { objects, hra, express };

// Timing comes from the coded AU, independently of the requested reader.
// Zero Express rate and frames indicate inherited ExSS static fields.
struct DtsHdUnit {
    size_t bytes;
    unsigned rate, frames, channels;
    DtsHdKind kind;
    bool buffered_xll{};
};
DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, int64_t position = 0, size_t offset = 0);

// The demuxer counts complete AUs before distributing Matroska padding.
// The scene reader consumes one AU at a time, keeping the packet location
// separate from the byte-stream and PCM clocks.
class DtsHdInput {
  public:
    DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream);
    unsigned sample_rate() const { return input_.sample_rate(); }
    std::span<const uint8_t> next();
    const TimedAudioInput &container() const { return input_; }
    std::span<const uint8_t> packet() const { return packet_; }
    uint64_t packet_count() const { return packets_; }
    size_t packet_offset() const { return offset_; }
    uint64_t source_offset() const;
    // Catalogue probes can retry the same AU with another reader.
    std::span<const uint8_t> current() const {
        return packet_.subspan(offset_, packet_.size() - remaining_.size() - offset_);
    }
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
