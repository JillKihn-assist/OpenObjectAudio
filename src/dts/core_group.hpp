// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core_span.hpp"
#include "core_subbands.hpp"
#include "xll_bed.hpp"

namespace ooa::dts {

// Synthesis and mixing advance on the ExSS clock. Wait until all active
// Core frames close, then replay the original intervals in wire order.
class CoreGroup {
    using Bytes = std::span<const std::uint8_t>;

    struct Packet {
        DtsAccessUnitResult unit;
        std::vector<std::uint8_t> bytes;
    };
    struct Window {
        unsigned id, first, count;
        DtsFrame frame;
        std::vector<std::uint8_t> data;
        std::vector<CoreBands> bands;
    };

public:
    unsigned pending(bool include_preroll = true) const noexcept {
        return static_cast<unsigned>(packets_.size()) - (include_preroll ? 0u : primed_);
    }
    unsigned delivered() const noexcept { return delivered_; }
    unsigned fallbacks() const noexcept { return fallbacks_; }

    // mask == 0 denotes the single asset already selected by the caller.
    template<class Decode>
    DtsPcmResult decode(DtsAccessUnitResult& unit, Bytes bytes, unsigned mask, bool preroll, Decode interval) {
        if (!collect(unit, bytes, mask, preroll)) return {};
        if (packets_.empty()) return interval(unit, bytes, preroll);
        DtsPcmResult output;
        delivered_ = pending(false);
        fallbacks_ = 0;
        try {
            for (index_ = 0; index_ < packets_.size(); ++index_) {
                auto& packet = packets_[index_];
                // Only an external primary can accompany the split assets.
                auto& frame = packet.unit.core;
                if (packet.unit.has_core()) frame.bytes = Bytes(packet.bytes).first(frame.frame_bytes);
                auto pcm = interval(packet.unit, packet.bytes, index_ < primed_);
                if (!pcm) {
                    // A physical AU's local offset cannot be applied to
                    // the group origin, especially after partial preroll.
                    pcm.error_offset = 0;
                    output = std::move(pcm);
                    break;
                }
                if (index_ < primed_ && !preroll) continue;
                fallbacks_ += pcm.compatibility_fallback;
                if (!output || preroll) output = std::move(pcm);
                else append(output, pcm);
            }
        } catch (std::string_view error) {
            // After collection, failures refer to the assembled group.
            // Leave no pending fragments in the source position report.
            output = packet_failure(error);
        }
        primed_ = 0;
        packets_.clear();
        windows_.clear();
        return output;
    }

    // Bind the interval before checking extension clocks or selecting a
    // residual reference. Decode the entire predictor window exactly once.
    CoreBands slice(DtsAccessUnitResult& unit, CoreSubbands& decoder);

private:
    bool collect(const DtsAccessUnitResult& unit, Bytes bytes, unsigned mask, bool preroll);
    static void append(DtsPcmResult& output, const DtsPcmResult& part);
    std::vector<CoreSpan> spans_;
    std::vector<Packet> packets_;
    std::vector<Window> windows_;
    unsigned index_{}, delivered_{}, primed_{}, fallbacks_{};
};

} // namespace ooa::dts
