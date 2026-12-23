// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <utility>

namespace cli {

// Offset and byte count of the sole AC-3/E-AC-3 data chunk. Other containers
// return nullopt. The seekable input is rewound, including on malformed WAVE.
std::optional<std::pair<std::uint64_t, std::uint64_t>> wave_audio_range(std::ifstream& input);

} // namespace cli
