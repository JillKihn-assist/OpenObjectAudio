// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "oamd_render_stream.hpp"
#include <ooa/oamd_renderer.hpp>

namespace ooa::test {

// The worker computes output offsets before handoff. Each plan borrows one
// bound slice, retained here until the callback returns the whole period.
struct PreparedPeriod {
    struct Slice {
        std::shared_ptr<const JocBoundFrame> frame;
        OamdRenderPlan plan;
        std::vector<float*> outputs;
    };
    std::vector<Slice> slices;

    OamdRenderError prepare(OamdRenderer& renderer) {
        for (auto& s : slices) {
            const auto result = renderer.prepare(*s.frame, s.plan);
            if (result.error != OamdRenderError::none) return result.error;
        }
        return OamdRenderError::none;
    }

    OamdRenderError execute() const noexcept {
        for (const auto& s : slices) {
            const auto error = s.plan.execute(s.outputs);
            if (error != OamdRenderError::none) return error;
        }
        return OamdRenderError::none;
    }
};

struct PeriodSource {
    Stream stream;
    unsigned packet_index{}, available{};

    void read(PreparedPeriod& period, unsigned samples, std::span<float* const> outputs, auto&& packet) {
        constexpr unsigned frame_samples = JocSignalDecoder::frame_samples;
        std::size_t used{};
        for (unsigned offset = 0; offset < samples;) {
            if (!available) {
                const unsigned sequence = packet_index ? (packet_index - 1) % 1023 + 1 : 0;
                stream.submit(packet(packet_index), std::int64_t{packet_index} * frame_samples, sequence);
                ++packet_index;
                available = frame_samples;
            }
            if (used == period.slices.size()) period.slices.emplace_back();
            auto& slice = period.slices[used++];
            const unsigned count = std::min(available, samples - offset);
            slice.frame = stream.take(count);
            slice.outputs.resize(outputs.size());
            for (std::size_t ch = 0; ch < outputs.size(); ++ch) slice.outputs[ch] = outputs[ch] + offset;
            offset += count;
            available -= count;
        }
        period.slices.resize(used);
    }
};
} // namespace ooa::test
