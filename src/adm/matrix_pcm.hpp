// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/adm_reader.hpp>
#include <map>
#include <span>

namespace ooa::adm_detail {

// PCM blocks in transport order. Offsets count the preceding physical tracks.
struct PcmBlock {
    const float* samples{};
    std::uint32_t channels{};
    std::uint32_t offset{};
};

class CompiledTimeline;
using DelayKey = std::pair<std::string, std::string>; // Track UID and input channel ID.
struct DelaySource {
    std::uint32_t track{};
    std::uint64_t delay{};
};
using DelayPlan = std::map<DelayKey, DelaySource>;
void include_delays(DelayPlan& plan, const AdmMetadata& metadata);

class MatrixHistory {
    struct Line {
        std::uint32_t track{};
        std::size_t depth{}, cursor{}, previous{};
        std::uint64_t first{}; // Earliest sample retained when the ring was resized.
        std::vector<float> ring;
        float before(std::size_t age, std::uint64_t heard) const noexcept;
    };
    std::map<DelayKey, Line> lines_;
    std::uint64_t heard_{};
    std::size_t depth_{};
public:
    // A file can replay samples. Live delivery needs one transaction of
    // rollback space until the host has published its borrowed views.
    void prepare(const DelayPlan& plan, std::size_t budget, bool live);
    void check_live(const CompiledTimeline& timeline, std::int64_t start, std::int64_t end) const;
    void clear() noexcept;
    void rewind() noexcept;
    std::size_t depth() const noexcept { return depth_; }
    void append(std::span<const PcmBlock> inputs, std::uint32_t count);
    void undo(std::uint32_t count) noexcept;
    void mix(std::span<float> samples, std::int64_t start, const AdmElementSource& source,
             std::span<const PcmBlock> inputs) const;
};

using SignalBindings = std::map<SignalId, std::size_t>;
SignalBindings index_bindings(const AdmMetadata& metadata);
void read_planes(SceneFrameData& data, const SignalBindings& bindings, const AdmMetadata& metadata,
                 std::span<const PcmBlock> inputs, const MatrixHistory& history);

} // namespace ooa::adm_detail
