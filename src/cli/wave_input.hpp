// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <utility>

namespace cli {

// One RIFF/RIFX/RF64/BW64 data extent. The header reports the declared sample count.
// The bitstream determines compressed frame boundaries and the decoded clock.
struct WaveInput {
    std::uint64_t offset{}, size{}, samples{};
    std::uint32_t sample_rate{};
    std::uint16_t channels{}, block_align{}, bits_per_sample{}, tag{};
    bool big_endian{};
    bool eac3{}; // Dolby Digital Plus uses its own subtype GUID.
};

// Other containers return nullopt. Rewind even on malformed WAVE.
std::optional<WaveInput> wave_input(std::ifstream& input);

// Compressed input for the standalone AC-3/E-AC-3 decoder.
std::optional<std::pair<std::uint64_t, std::uint64_t>> wave_audio_range(std::ifstream& input);

} // namespace cli
