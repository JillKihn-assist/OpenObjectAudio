// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ace_lfe.hpp"
#include "ace_stream.hpp"
#include <ooa/dts_uhd_probe.hpp>
#include <ooa/speaker_layout.hpp>
#include <vector>

namespace ooa::dts::ace {

// TS 103 491 Annex F.2: one full channel mix, up to nine full-range
// channels plus a single LFE. Stream order and speaker order are separate.
struct Format {
    unsigned rate{}, lfe{}, mono{}, stereo{};
    bool deemphasis{}, compact{};
    std::array<unsigned, 9> bands{};
    unsigned streams() const { return mono + stereo; }
    unsigned channels() const { return lfe + mono + 2 * stereo; }
};

struct Packet {
    Format format;
    SpeakerLayout layout;
    unsigned header_bytes{}, padding{};
    Bytes lfe;
    std::array<Bytes, 9> payloads{};
};

Packet parse_packet(const DtsUhdFrame& frame, Bytes unit, const Format& previous);

// Measured across the full-range streams that carry coded bands, including
// preroll. Excess whole bytes are useful when comparing allocation models.
struct AllocationStats {
    std::array<std::uint64_t, 6> models{};
    std::uint64_t streams_with_spare_bytes{};
    std::uint64_t nonzero_spare_streams{};
    std::uint64_t over_budget_streams{};
    unsigned max_spare_bits{};
    int max_deficit_bits{};
};

class Decoder {
    struct Lane {
        Stream previous;
        Synthesis synthesis;
    };
    Format format_{};
    SpeakerLayout layout_;
    LfeState bass_{};
    std::vector<Lane> lanes_;
    std::vector<Plane> output_;
    Prediction prediction_;
    AllocationStats stats_;
    std::span<const Plane> pcm();
public:
    explicit Decoder(Prediction prediction = Prediction::uniform11) : prediction_(prediction) {}
    // One lookahead AU. Output borrows decoder storage until the next
    // operation. A failed decode terminates this stream.
    std::span<const Plane> decode(const Packet&, bool sync);
    std::span<const Plane> finish();
    const AllocationStats& allocation_stats() const noexcept { return stats_; }
};

} // namespace ooa::dts::ace
