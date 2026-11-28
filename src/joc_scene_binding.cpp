// SPDX-License-Identifier: Apache-2.0
#include <ooa/joc_scene_binding.hpp>

#include <algorithm>
#include <functional>
#include <limits>

namespace ooa {
namespace {

using Status = JocBindingStatus;
using Source = std::shared_ptr<const JocBindingMetadata>;
constexpr std::int64_t frame_samples = JocSignalDecoder::frame_samples;
constexpr std::int64_t delay = JocSignalDecoder::peak_delay_samples;
constexpr std::int64_t tail = JocSignalDecoder::tail_samples;
constexpr auto max_sample = std::numeric_limits<std::int64_t>::max();
constexpr auto min_sample = std::numeric_limits<std::int64_t>::min();

// Category and native identity are separate from slot rank and plane storage.
// Each low field is wider than the corresponding OAMD v0 transmitted field.
ElementId element_id(const OamdSlot& slot) {
    constexpr std::uint64_t category = std::uint64_t{1} << 32;
    if (auto bed = std::get_if<OamdBedSlot>(&slot))
        return ElementId{category + (bed->instance << 8) + static_cast<unsigned>(bed->speaker)};
    if (auto isf = std::get_if<OamdIsfSlot>(&slot))
        return ElementId{2 * category + (isf->format << 16) +
                         (static_cast<unsigned>(isf->ring) << 8) + isf->number};
    return ElementId{3 * category + std::get<OamdDynamicSlot>(slot).ordinal};
}

Status bind_slots(const OamdFrame& frame, std::vector<JocBoundSlot>& slots,
                  std::size_t& rows, bool& lfe) {
    const auto& program = frame.program;
    if (program.slots.empty() ||
        std::ranges::any_of(frame.issues, [](const OamdDiagnostic& diagnostic) {
            return diagnostic.issue == OamdIssue::unverified_nonstandard_order ||
                   diagnostic.issue == OamdIssue::reserved_program_category;
        })) return Status::unresolved_program;

    slots.reserve(program.slots.size());
    for (const auto& slot : program.slots) {
        const auto* bed = std::get_if<OamdBedSlot>(&slot);
        if (bed && bed->speaker == OamdSpeaker::lfe2)
            return Status::unsupported_lfe_assignment;
        if (bed && bed->speaker == OamdSpeaker::lfe) {
            if (lfe) return Status::unsupported_lfe_assignment;
            lfe = true;
            slots.push_back({element_id(slot), SignalId{1}, slot, BaseLfe{}});
        } else {
            slots.push_back({element_id(slot), SignalId{2 + rows}, slot, JocRow{rows}});
            ++rows;
        }
    }
    return Status::ok;
}

// Known values may come from different signalled updates. If no value is
// available, preserve the native reason (e.g. reserved versus missing).
template<class T, class Equal = std::equal_to<>>
bool same_input(const OamdValue<T>& a, const OamdValue<T>& b, Equal equal = {}) {
    if (a.value && b.value) return equal(*a.value, *b.value);
    return !a.value && !b.value && a.origin == b.origin;
}

bool reuses(OamdUpdateMode mode, const std::optional<unsigned>& mask, unsigned bit) {
    return mode == OamdUpdateMode::reuse || (mode == OamdUpdateMode::mixed && !(*mask & bit));
}

// §5.6.1.1: only a differential predecessor is clamped before adding deltas.
// Current-block precision, distance and screen metadata are independent inputs.
std::array<int, 3> delta_base(const OamdPosition& p) {
    auto coarse = p.coarse;
    if (p.differential) {
        coarse[0] = std::clamp(coarse[0], 0, 62);
        coarse[1] = std::clamp(coarse[1], 0, 62);
        coarse[2] = std::clamp(coarse[2], -15, 15);
    }
    return coarse;
}

bool same_block_inputs(const OamdObjectState& event, const OamdObjectState& coded,
                       const OamdObjectState& temporal) {
    const auto basic = [&](unsigned bit) { return reuses(event.basic_mode, event.basic_mask, bit); };
    const auto render = [&](unsigned bit) { return reuses(event.render_mode, event.render_mask, bit); };
    if ((basic(1) && !same_input(coded.gain_db, temporal.gain_db)) ||
        (basic(2) && !same_input(coded.priority, temporal.priority))) return false;

    if (render(1)) {
        // Reuse carries coarse coordinates and distance. The current block
        // supplies its own refinement, including a return to zero refinement.
        if (!same_input(coded.position, temporal.position, [](const auto& a, const auto& b) {
            return a.coarse == b.coarse && a.differential == b.differential &&
                   a.distance_factor == b.distance_factor;
        })) return false;
    } else if ((event.position.value && event.position.value->differential) ||
               event.position.origin == OamdOrigin::missing_predecessor) {
        if (!same_input(coded.position, temporal.position, [](const auto& a, const auto& b) {
            return delta_base(a) == delta_base(b);
        })) return false;
    }
    if (render(2) && !same_input(coded.zones, temporal.zones, [](const auto& a, const auto& b) {
            return a.horizontal == b.horizontal && a.elevation == b.elevation;
        })) return false;
    if (render(4) && !same_input(coded.size, temporal.size)) return false;
    if (render(8) && !same_input(coded.screen, temporal.screen, [](const auto& a, const auto& b) {
            return a.referenced == b.referenced && a.screen_factor == b.screen_factor &&
                   a.depth_factor == b.depth_factor;
        })) return false;
    // Full reuse also inherits snap. Mixed/full updates carry a snap bit.
    return event.render_mode != OamdUpdateMode::reuse || same_input(coded.snap, temporal.snap);
}

bool accepts_predecessor(const JocBoundUpdate& event, const JocBoundUpdate* previous) {
    const auto& element = std::get<OamdObjects>(event.source->native.elements[event.element_index].data);
    const auto& states = element.updates[event.update_index].objects;
    constexpr OamdValue<double> missing_predecessor{};
    for (std::size_t slot = 0; slot < states.size(); ++slot) {
        const auto& state = states[slot];
        const auto* temporal = previous ? &previous->native().objects[slot] : nullptr;
        // For mode 1 the resolved native value represents the input divergence,
        // including the decoder's consensus at a multi-element owner boundary.
        if (state.divergence_reused && !same_input(state.divergence,
                temporal ? temporal->divergence : missing_predecessor))
            return false;
        if (event.update_index) {
            // The previous block of this element precedes this event in every
            // accepted timeline. Only an inserted intervening event changes it.
            const auto& coded = element.updates[event.update_index - 1].objects[slot];
            if (!same_block_inputs(state, coded, *temporal)) return false;
        }
    }
    return true;
}

Status order_updates(std::vector<JocBoundUpdate>& pending, const Source& source,
                     const std::optional<JocBoundUpdate>& current,
                     std::optional<std::int64_t> last_owner_final_start) {
    // Validate the final timeline once. An intermediate insertion order can
    // create a temporary predecessor that no sample will ever observe.
    std::ranges::sort(pending, {}, &JocBoundUpdate::start_sample);
    const JocBoundUpdate* previous = current ? &*current : nullptr;
    for (const auto& event : pending) {
        if (previous && event.start_sample == previous->start_sample) return Status::conflicting_time;
        bool changed = previous && previous->source == source; // Existing event after an insertion.
        if (event.source == source) {
            if (event.update_index) {
                changed = !previous || previous->source != source ||
                          previous->element_index != event.element_index ||
                          previous->update_index + 1 != event.update_index;
            } else {
                const auto prior_start = previous ? std::optional{previous->start_sample} : std::nullopt;
                changed = prior_start != last_owner_final_start;
            }
        }
        if (changed && !accepts_predecessor(event, previous)) return Status::dependent_update_order;
        previous = &event;
    }
    return Status::ok;
}

} // namespace

const OamdUpdate& JocBoundUpdate::native() const noexcept {
    return std::get<OamdObjects>(source->native.elements[element_index].data).updates[update_index];
}

std::span<const float> JocBoundFrame::samples(SignalId id) const noexcept {
    for (const auto& binding : audio_owner->slots) {
        if (binding.signal != id) continue;
        if (auto row = std::get_if<JocRow>(&binding.source)) return audio.row(row->index);
        return audio.lfe();
    }
    return {};
}

struct JocSceneBinding::State {
    Source owner;
    std::size_t rows{};
    bool lfe{}, closed{}, started{};
    std::int64_t next_audio{}, regular_end{};
    std::vector<Source> payloads;
    Source prior_unknown_coverage;
    std::optional<JocBoundUpdate> previous, current;
    // Time boundary of the latest owner carrying object updates. Used only
    // to recognize uninterrupted submission order, never as a property value.
    std::optional<std::int64_t> last_owner_final_start;
    std::vector<JocBoundUpdate> updates;
};

JocSceneBinding::JocSceneBinding() : state_(std::make_unique<State>()) {}
JocSceneBinding::~JocSceneBinding() = default;

Status JocSceneBinding::submit(JocBindingOrigin origin, const OamdFrame& frame) {
    auto& state = *state_;
    if (state.closed) return Status::input_closed;
    if (state.owner && state.next_audio != state.regular_end) return Status::need_audio;
    const auto& info = origin.owner;
    const auto start = info.start_sample;
    if (info.sample_count != frame_samples || info.sample_rate == 0 ||
        start < min_sample + delay || start > max_sample - (frame_samples + tail - delay))
        return Status::invalid_interval;
    if (state.owner) {
        const auto& last = state.owner->origin.owner;
        if (last.epoch != info.epoch || last.sample_rate != info.sample_rate ||
            start != last.start_sample + frame_samples) return Status::discontinuity;
        if (state.owner->native.program.slots != frame.program.slots)
            return Status::topology_change;
    }
    const auto offset = origin.oamd_config.sample_offset.value_or(0);
    if (offset > 2047) return Status::invalid_interval;
    const auto applies_at = start + offset;
    std::optional<std::int64_t> coverage_end;
    if (const auto duration = origin.oamd_config.duration) {
        // H.2.2.3.4: at most two groups of variable_bits(11).
        constexpr std::uint64_t max_duration = (2048ULL << 11) + 2047;
        if (*duration > max_duration || applies_at > max_sample - static_cast<std::int64_t>(*duration))
            return Status::invalid_interval;
        coverage_end = applies_at + static_cast<std::int64_t>(*duration);
    } else if (offset < frame_samples) {
        coverage_end = start + frame_samples;
    }

    auto source = std::make_shared<JocBindingMetadata>();
    source->origin = std::move(origin);
    source->applies_at = applies_at;
    source->coverage_end = coverage_end;
    source->native = frame;
    std::size_t rows{};
    bool lfe{};
    if (auto status = bind_slots(source->native, source->slots, rows, lfe); status != Status::ok)
        return status;

    // §5.3.2 permits eight updates per object per codec frame. All default
    // object elements share the programme's slots and may contribute updates.
    std::size_t count{};
    std::vector<JocBoundUpdate> pending;
    std::optional<std::int64_t> owner_final_start;
    for (std::size_t element = 0; element < frame.elements.size(); ++element) {
        const auto* objects = std::get_if<OamdObjects>(&frame.elements[element].data);
        if (!objects) continue;
        count += objects->updates.size();
        if (count > 8) return Status::too_many_updates;
        for (std::size_t i = 0; i < objects->updates.size(); ++i) {
            const auto& update = objects->updates[i];
            if (applies_at > max_sample - update.start_sample) return Status::invalid_interval;
            const auto begin = applies_at + update.start_sample;
            if (begin > max_sample - update.ramp_samples) return Status::invalid_interval;
            JocBoundUpdate event{source, element, i, begin, begin + update.ramp_samples};
            pending.push_back(std::move(event));
            if (!owner_final_start || begin > *owner_final_start) owner_final_start = begin;
        }
    }
    if (owner_final_start) {
        pending.insert(pending.end(), state.updates.begin(), state.updates.end());
        auto status = order_updates(pending, source, state.current, state.last_owner_final_start);
        if (status != Status::ok) return status;
    }
    state.payloads.push_back(source);
    if (owner_final_start) {
        state.updates = std::move(pending);
        state.last_owner_final_start = owner_final_start;
    }
    if (!state.owner) state.next_audio = start - delay;
    state.owner = std::move(source);
    state.regular_end = start - delay + frame_samples;
    state.rows = rows;
    state.lfe = lfe;
    return Status::ok;
}

JocBindingResult JocSceneBinding::bind(const JocSignalBlock& block) {
    auto& state = *state_;
    if (!state.owner) return {state.closed ? Status::end_of_stream : Status::need_metadata, {}};
    const auto& info = block.info();
    const auto& origin = state.owner->origin.owner;
    const bool at_tail = state.next_audio >= state.regular_end;
    if (at_tail && !state.closed) return {Status::need_metadata, {}};
    const auto limit = state.regular_end + (at_tail ? tail : 0);
    if (state.next_audio == limit) return {Status::end_of_stream, {}};
    if (info.filter_tail != at_tail || info.epoch != origin.epoch ||
        info.sample_rate != origin.sample_rate || info.start_sample != state.next_audio ||
        info.sample_count == 0 || info.sample_count > limit - state.next_audio)
        return {Status::incompatible_audio, {}};
    if (state.started && info.boundary != JocSignalBoundary::continuous)
        return {Status::discontinuity, {}};
    if (state.rows != block.row_count()) return {Status::incompatible_rows, {}};
    if (state.lfe && block.lfe().empty()) return {Status::missing_lfe, {}};
    if (!state.lfe && !block.lfe().empty()) return {Status::unexpected_lfe, {}};

    const auto end = state.next_audio + info.sample_count;
    const auto update_end = std::ranges::lower_bound(state.updates, end, {}, &JocBoundUpdate::start_sample);
    auto frame = std::make_shared<JocBoundFrame>();
    frame->audio = block;
    frame->audio_owner = state.owner;
    // An expiring carrier window never resets a signalled OAMD ramp (§5.3).
    // Gaps and overlaps are represented by the actual intervals, without a
    // precedence rule for competing frame-level attributes.
    frame->prior_unknown_coverage = state.prior_unknown_coverage;
    for (const auto& payload : state.payloads) {
        if (payload->applies_at < end) frame->payloads.push_back(payload);
    }
    frame->previous = state.previous;
    frame->current = state.current;
    frame->updates.assign(state.updates.begin(), update_end);

    for (const auto& payload : frame->payloads) {
        if (!payload->coverage_end && (!state.prior_unknown_coverage ||
            payload->applies_at >= state.prior_unknown_coverage->applies_at))
            state.prior_unknown_coverage = payload;
    }
    std::erase_if(state.payloads, [end](const Source& payload) {
        return payload->applies_at < end && payload->coverage_end.value_or(payload->applies_at) <= end;
    });
    for (const auto& update : frame->updates) {
        state.previous = state.current;
        state.current = update;
    }
    state.updates.erase(state.updates.begin(), update_end);
    state.next_audio = end;
    state.started = true;
    return {Status::ok, std::move(frame)};
}

void JocSceneBinding::finish() noexcept { state_->closed = true; }
void JocSceneBinding::reset() noexcept { *state_ = {}; }

} // namespace ooa
