// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/renderer.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ooa::detail {

inline bool subwoofer(const Speaker& speaker) {
    return speaker.role == SpeakerRole::lfe || speaker.role == SpeakerRole::lfe2;
}

// Front and rear pairs at 60° are distinct from the high pairs that
// share their role names. The built-in 30° and 45° layouts use the high
// tier. A middle pair may be called top-side on the destination bus.
inline auto mix_output(const SpeakerLayout& bus, const SpeakerLayout& target, const Speaker& source) {
    using enum SpeakerRole;
    const auto named = std::ranges::find(target, source.role, &Speaker::role);
    switch (source.role) {
    case top_front_left: case top_front_right: case top_rear_left: case top_rear_right:
        if (named != target.end() && source.position && named->position &&
            (source.position->elevation == 60) != (named->position->elevation == 60))
            return target.end();
        break;
    case top_middle_left: case top_middle_right:
        if (named == target.end()) {
            const auto alias = source.role == top_middle_left ? top_side_left : top_side_right;
            if (std::ranges::find(bus, alias, &Speaker::role) == bus.end())
                return std::ranges::find(target, alias, &Speaker::role);
        }
        break;
    default: break;
    }
    return named;
}

// Candidate groups are ordered by time. Equal ranks retain declaration order.
inline std::vector<const LayoutMix*> select_mixes(const SceneElement& element, const SpeakerLayout& target) {
    std::vector<const LayoutMix*> selected;
    if (element.layout_mixes.empty()) return selected;
    const auto full = target.size() - static_cast<std::size_t>(std::ranges::count_if(target, subwoofer));
    for (const auto& mix : element.layout_mixes) {
        if (!mix.extend && mix.layout.size() != full) continue;
        if (!std::ranges::all_of(mix.layout, [&](const Speaker& speaker) {
                return mix_output(mix.layout, target, speaker) != target.end();
            })) continue;
        if (selected.empty() || selected.back()->begin != mix.begin) {
            selected.push_back(&mix);
        } else {
            const auto& prior = *selected.back();
            if (mix.fallback != prior.fallback ? !mix.fallback : mix.layout.size() > prior.layout.size())
                selected.back() = &mix;
        }
    }
    return selected;
}

struct MixedFrame {
    std::shared_ptr<const SceneFrame> frame; // Empty when no replacement was selected.
    RenderError error{};
};

// Resolve before adapting missing bed roles. Every term reads an original
// frame plane, including signals shared by several beds or HOA elements.
inline MixedFrame apply_layout_mixes(const SceneFrame& frame, const SpeakerLayout& target, bool trim = false) {
    const auto& source = frame.data();
    const auto count = source.info.sample_count;
    std::optional<SceneFrameData> data;
    std::uint64_t signal = UINT64_MAX, element = UINT64_MAX;
    const auto add_plane = [&](std::vector<float> samples) {
        while (frame.plane(SignalId{signal})) --signal;
        const SignalId id{signal--};
        data->planes.push_back({id, std::move(samples)});
        return id;
    };
    for (auto it = source.elements.begin(); it != source.elements.end(); ++it) {
        const auto& input = *it;
        const auto mixes = select_mixes(input, target);
        if (mixes.empty()) {
            if (data) data->elements.push_back(input);
            continue;
        }
        if (!data) {
            data.emplace();
            data->info = source.info;
            data->planes = source.planes;
            data->elements.assign(source.elements.begin(), it);
        }

        std::vector<std::vector<double>> bus(target.size());
        std::uint32_t covered = 0;
        for (const auto* mix : mixes) {
            covered += mix->end - mix->begin;
            const auto begin = trim ? std::max(mix->begin, source.info.codec_valid.begin.value_or(0)) : mix->begin;
            const auto end = trim ? std::min(mix->end, source.info.codec_valid.end.value_or(count)) : mix->end;
            for (const auto& term : mix->terms) {
                const auto pos = mix_output(mix->layout, target, mix->layout[term.output]);
                auto& out = bus[static_cast<std::size_t>(pos - target.begin())];
                if (out.empty()) out.resize(count);
                const auto& samples = frame.plane(term.signal)->samples;
                for (auto n = begin; n < end; ++n) out[n] += term.gain * samples[n];
            }
        }

        DirectSpeakers routed;
        auto id = input.id;
        if (covered < count) {
            // Preserve the original routing in gaps. Only this element's
            // private planes are muted on the intervals served by the bus.
            auto original = input.content;
            const auto gate = [&](SignalId& channel) {
                auto samples = frame.plane(channel)->samples;
                for (const auto* mix : mixes)
                    std::fill(samples.begin() + mix->begin, samples.begin() + mix->end, 0.f);
                channel = add_plane(std::move(samples));
            };
            if (auto* bed = std::get_if<DirectSpeakers>(&original)) {
                for (std::size_t i = 0; i < bed->layout.size(); ++i)
                    if (!subwoofer(bed->layout[i])) gate(bed->signals[i]);
            } else {
                for (auto& part : std::get<HoaScene>(original).components) gate(part.signal);
            }
            data->elements.push_back({id, std::move(original)});
            while (std::ranges::find(source.elements, ElementId{element}, &SceneElement::id) != source.elements.end())
                --element;
            id = ElementId{element--};
        } else if (const auto* bed = std::get_if<DirectSpeakers>(&input.content);
                   bed && std::ranges::any_of(target, subwoofer)) {
            // A full replacement bypasses the source bed's directional
            // channels. Keep the original LFEs on the normal LFE path.
            for (std::size_t i = 0; i < bed->layout.size(); ++i) {
                if (!subwoofer(bed->layout[i])) continue;
                routed.layout.push_back(bed->layout[i]);
                routed.signals.push_back(bed->signals[i]);
            }
        }
        for (std::size_t i = 0; i < bus.size(); ++i) {
            if (bus[i].empty()) continue;
            for (double v : bus[i])
                if (!(std::abs(v) <= std::numeric_limits<float>::max())) return {{}, RenderError::numeric_overflow};
            routed.layout.push_back(target[i]);
            routed.signals.push_back(add_plane({bus[i].begin(), bus[i].end()}));
        }
        if (!routed.layout.empty()) data->elements.push_back({id, std::move(routed)});
    }
    if (!data) return {};
    auto result = SceneFrame::create(*data, frame.smoothing(), frame.output_gains(), frame.gain_history_resets());
    if (!result) return {{}, RenderError::backend_failure};
    return {std::move(result.frame)};
}

} // namespace ooa::detail
