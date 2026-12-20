// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/adm_reader.hpp>
#include <map>
#include <span>
#include <tuple>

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
// Leaf object, decoder pack and instance, encoder pack, encoded channel.
using BusKey = std::tuple<std::string, std::string, std::size_t, std::string, std::string>;
struct DelayPlan {
    std::map<DelayKey, DelaySource> inputs;
    std::map<BusKey, std::uint64_t> buses;
};
void include_delays(DelayPlan& plan, const AdmMetadata& metadata);

class MatrixHistory {
    template<class T>
    struct Line {
        std::size_t depth{}, cursor{}, previous{};
        std::uint64_t first{}; // Earliest sample retained when the ring was resized.
        std::vector<T> ring;
        T before(std::size_t age, std::uint64_t heard) const noexcept;
        void resize(std::size_t size, std::uint64_t heard, bool live);
        void advance(std::uint32_t count) noexcept;
    };
    struct InputLine : Line<float> {
        std::uint32_t track{};
    };
    struct BusLine : Line<double> {
        bool pending{}, holes{};
    };
    struct Mixer;
    std::map<DelayKey, InputLine> lines_;
    std::map<BusKey, BusLine> buses_;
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
    bool has_bus_history() const noexcept { return !buses_.empty(); }
    void append(std::span<const PcmBlock> inputs, std::uint32_t count,
                const AdmMetadata* snapshot = nullptr, std::int64_t start = 0);
    void undo(std::uint32_t count) noexcept;
    void mix(std::span<float> samples, std::int64_t start, const AdmElementSource& source,
             std::span<const PcmBlock> inputs) const;
};

using SignalBindings = std::map<SignalId, std::size_t>;
SignalBindings index_bindings(const AdmMetadata& metadata);
void read_planes(SceneFrameData& data, const SignalBindings& bindings, const AdmMetadata& metadata,
                 std::span<const PcmBlock> inputs, const MatrixHistory& history);

} // namespace ooa::adm_detail
