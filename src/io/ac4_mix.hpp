// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../ac4/associated_mix.hpp"
#include "../container/pcm_edits.hpp"
#include "error.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ooa::io {

struct Ac4MixOptions {
    ac4::AssociatedMix::Mode mode{ac4::AssociatedMix::Mode::combined};
    double associated_gain_db{};
    // Zero-based transmission AU and the mode from that AU onward.
    std::vector<std::pair<std::uint64_t, ac4::AssociatedMix::Mode>> switches;
    std::optional<unsigned> stream, index, id;
    bool movie_time{};
};

struct Ac4MixReport {
    unsigned sample_rate{}, frame_rate_index{}, main_group{}, associated_group{}, associated_channels{};
    unsigned first_index{}, first_count{};
    std::optional<unsigned> first_id, classifier;
    std::vector<ac4::AssociatedMix::Label> speakers;
    std::uint64_t switches{}, drc_frames{}, dialogue_frames{}, emdf_payloads{}, associated_frames{};
    double min_level{}, max_level{};
};

// Timeline, when present, precedes all decoded intervals. Seekable
// destinations can place repeated edits, sequential callbacks need
// media intervals in increasing order.
struct Ac4MixSink {
    std::function<void(mp4::PcmTimeline)> timeline;
    std::function<void(const Ac4MixReport&, std::span<float>)> interval;
};

Ac4MixReport decode_ac4_mix_file(const std::filesystem::path&, const Ac4MixOptions&, const Ac4MixSink&);

} // namespace ooa::io
