// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_directory.hpp>

#include <string_view>
#include <vector>

namespace ooa {

// TS 103 491 Table 4-2. Channel indices are zero-based and continue
// across both sets of a 0x42 chunk, in the original (uncoded) order.
struct DtsUhdXllSignal {
    unsigned chunk_index{}, channel_index{};
    std::vector<float> pcm{}; // Owned mono samples, unity full scale.
};

struct DtsUhdXllResult {
    std::string_view error{};
    unsigned sample_rate{}, frames{};
    std::vector<DtsUhdXllSignal> signals{};
    bool muted{}; // Scheduled PBR interval with no decoded signals.
    explicit operator bool() const noexcept { return muted || !signals.empty(); }
};

// Worker operation. Supply one parsed directory with a complete XLL frame:
// one 0x40 header followed by 0x41/0x42 chunks. The object-waveform profile
// uses independent signals with 16–24 significant bits in 16- or
// 24-bit storage, without speaker maps. Above 96 kHz, two equally
// sampled bands and their AU history reconstruct the full-rate signal.
// Metadata supplies the association between signals and objects.
[[nodiscard]] DtsUhdXllResult decode_dts_uhd_xll(const DtsUhdDirectory& frame);

} // namespace ooa
