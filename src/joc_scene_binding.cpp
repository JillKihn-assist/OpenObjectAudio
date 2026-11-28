// SPDX-License-Identifier: Apache-2.0
#include <ooa/joc_scene_binding.hpp>
#include "oamd_references.hpp"

#include <algorithm>
#include <functional>
#include <limits>

namespace ooa {
namespace {

using Status = JocBindingStatus;
using Source = std::shared_ptr<const JocBindingMetadata>;
constexpr std::int64_t frame_samples = JocSignalDecoder::frame_samples;
constexpr auto max_sample = std::numeric_limits<std::int64_t>::max();
constexpr auto min_sample = std::numeric_limits<std::int64_t>::min();

// submit() checks the exclusive owner end before evaluating the signal clock.
bool fits_signal_interval(std::int64_t start, JocSignalTiming timing) {
    return start >= min_sample + timing.delay_samples &&
           start + frame_samples - timing.delay_samples <= max_sample - timing.tail_samples;
}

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

Status bind_slots(const OamdFrame& frame, std::vector<JocBoundSlot>* slots,
                  std::size_t& rows, bool& lfe) {
    const auto& program = frame.program;
    if (program.slots.empty() ||
        std::ranges::any_of(frame.issues, [](const OamdDiagnostic& diagnostic) {
            return diagnostic.issue == OamdIssue::unverified_nonstandard_order ||
                   diagnostic.issue == OamdIssue::reserved_program_category;
        })) return Status::unresolved_program;

    if (slots) slots->reserve(program.slots.size());
    for (const auto& slot : program.slots) {
        const auto* bed = std::get_if<OamdBedSlot>(&slot);
        if (bed && bed->speaker == OamdSpeaker::lfe2)
            return Status::unsupported_lfe_assignment;
        if (bed && bed->speaker == OamdSpeaker::lfe) {
            if (lfe) return Status::unsupported_lfe_assignment;
            lfe = true;
            if (slots) slots->push_back({element_id(slot), SignalId{1}, slot, BaseLfe{}});
        } else {
            if (slots) slots->push_back({element_id(slot), SignalId{2 + rows}, slot, JocRow{rows}});
            ++rows;
        }
    }
    return Status::ok;
}

Status match_audio(std::size_t required_rows, bool required_lfe, std::size_t rows, bool has_lfe) noexcept {
    if (required_rows != rows) return Status::incompatible_rows;
    if (required_lfe && !has_lfe) return Status::missing_lfe;
    if (!required_lfe && has_lfe) return Status::unexpected_lfe;
    return Status::ok;
}

struct Pending {
    JocBoundUpdate event;
    // Owner submission order, then event time within that owner. The decoder
    // supplies the actual coded divergence value (including extension ambiguity).
    std::uint64_t ordinal{};
    std::int64_t start() const { return event.start_sample; }
};

bool same_divergence(const OamdValue<double>& a, const OamdValue<double>& b) {
    return a.value == b.value && (a.value || a.origin == b.origin);
}

void resolve_divergence(OamdObjectState& object, const JocBoundUpdate* previous, std::size_t slot,
                        bool adjacent, bool unique_predecessor) {
    const auto temporal = previous ? previous->effective().objects[slot].divergence : OamdValue<double>{};
    if (!adjacent) {
        if (!same_divergence(object.divergence, temporal)) {
            object.divergence = {OamdOrigin::ambiguous_predecessor, {}};
            object.divergence_temporal_candidate = temporal;
        }
        return;
    }
    if (!previous || !unique_predecessor) return;
    object.divergence = {temporal.value ? OamdOrigin::previous_update : temporal.origin, temporal.value};
    if (temporal.origin == OamdOrigin::ambiguous_predecessor) object.divergence_temporal_candidate = temporal;
}

JocBoundUpdate resolve(const Pending& pending, const std::optional<JocBoundUpdate>& previous,
                       std::uint64_t last_ordinal) {
    auto event = pending.event;
    const auto& native = event.native();
    const bool adjacent = pending.ordinal == last_ordinal + 1;
    const bool unique_predecessor = event.update_index != 0 || event.source->native.unique_divergence_predecessor;
    const auto* prior = previous ? &previous->effective() : nullptr;
    std::shared_ptr<OamdUpdate> resolved;
    for (std::size_t i = 0; i < native.objects.size(); ++i) {
        const auto& raw = native.objects[i];
        auto object = raw;
        const auto* old = prior ? &prior->objects[i] : nullptr;
        const auto& slots = resolved ? resolved->objects : native.objects;
        detail::resolve_oamd_references(object, old, i ? &slots[i - 1] : nullptr);
        if (object.divergence_reused)
            resolve_divergence(object, previous ? &*previous : nullptr, i, adjacent, unique_predecessor);
        if (object != raw) {
            if (!resolved) resolved = std::make_shared<OamdUpdate>(native);
            resolved->objects[i] = std::move(object);
        }
    }
    event.resolved = std::move(resolved);
    return event;
}

} // namespace

std::optional<JocCarrierInterval> JocBindingOrigin::interval() const noexcept {
    const auto start = owner.start_sample;
    const auto offset = oamd_config.sample_offset.value_or(0);
    if (offset > 2047 || start > max_sample - offset) return {};
    const auto applies_at = start + offset;
    std::optional<std::int64_t> coverage_end;
    if (const auto duration = oamd_config.duration) {
        // H.2.2.3.4: at most two groups of variable_bits(11).
        constexpr std::uint64_t max_duration = (2048ULL << 11) + 2047;
        if (*duration > max_duration || applies_at > max_sample - static_cast<std::int64_t>(*duration))
            return {};
        coverage_end = applies_at + static_cast<std::int64_t>(*duration);
    } else if (offset < owner.sample_count) {
        if (start > max_sample - owner.sample_count) return {};
        coverage_end = start + owner.sample_count;
    }
    return JocCarrierInterval{applies_at, coverage_end};
}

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
    bool lfe{}, closed{};
    std::optional<JocSignalInfo> last_audio;
    std::uint32_t regular_remaining{}, tail_remaining{};
    std::vector<Source> payloads;
    Source prior_unknown_coverage;
    std::optional<JocBoundUpdate> previous, current;
    std::uint64_t submitted_ordinal{}, delivered_ordinal{};
    std::vector<Pending> updates;
};

JocSceneBinding::JocSceneBinding() : state_(std::make_unique<State>()) {}
JocSceneBinding::~JocSceneBinding() = default;

Status JocSceneBinding::check_topology(const OamdFrame& frame, std::size_t rows, bool has_lfe) {
    std::size_t required_rows{};
    bool required_lfe{};
    if (auto status = bind_slots(frame, nullptr, required_rows, required_lfe); status != Status::ok)
        return status;
    return match_audio(required_rows, required_lfe, rows, has_lfe);
}

Status JocSceneBinding::submit(JocBindingOrigin origin, const OamdFrame& frame) {
    auto& state = *state_;
    if (state.closed) return Status::input_closed;
    if (state.regular_remaining) return Status::need_audio;
    const auto& info = origin.owner;
    const auto start = info.start_sample;
    if (info.sample_count != frame_samples || info.sample_rate == 0 ||
        start > max_sample - frame_samples ||
        (state.last_audio && !fits_signal_interval(start, state.last_audio->timing)))
        return Status::invalid_interval;
    if (state.owner) {
        const auto& last = state.owner->origin.owner;
        if (last.epoch != info.epoch || last.sample_rate != info.sample_rate ||
            start != last.start_sample + frame_samples) return Status::discontinuity;
        if (state.owner->native.program.slots != frame.program.slots)
            return Status::topology_change;
    }
    const auto interval = origin.interval();
    if (!interval) return Status::invalid_interval;
    const auto applies_at = interval->applies_at;

    auto source = std::make_shared<JocBindingMetadata>();
    source->origin = std::move(origin);
    source->applies_at = applies_at;
    source->coverage_end = interval->coverage_end;
    source->native = frame;
    std::size_t rows{};
    bool lfe{};
    if (auto status = bind_slots(source->native, &source->slots, rows, lfe); status != Status::ok)
        return status;

    // §5.3.2 permits eight updates per object per codec frame. All default
    // object elements share the programme's slots and may contribute updates.
    std::size_t count{};
    std::vector<Pending> pending;
    for (std::size_t element = 0; element < frame.elements.size(); ++element) {
        const auto* objects = std::get_if<OamdObjects>(&frame.elements[element].data);
        if (!objects) continue;
        count += objects->updates.size();
        if (count > 8) return Status::too_many_updates;
        for (std::size_t i = 0; i < objects->updates.size(); ++i) {
            const auto& update = objects->updates[i];
            if (update.objects.size() != frame.program.slots.size()) return Status::unresolved_program;
            if (applies_at > max_sample - update.start_sample) return Status::invalid_interval;
            const auto begin = applies_at + update.start_sample;
            if (begin > max_sample - update.ramp_samples) return Status::invalid_interval;
            pending.push_back({{source, element, i, begin, begin + update.ramp_samples, {}}, 0});
        }
    }
    auto ordinal = state.submitted_ordinal;
    if (!pending.empty()) {
        std::ranges::sort(pending, {}, &Pending::start);
        for (auto& update : pending) update.ordinal = ++ordinal;
        pending.insert(pending.end(), state.updates.begin(), state.updates.end());
        std::ranges::sort(pending, {}, &Pending::start);
        if (std::ranges::adjacent_find(pending, std::equal_to<>{}, &Pending::start) != pending.end())
            return Status::conflicting_time;
    }
    state.payloads.push_back(source);
    if (!pending.empty()) state.updates = std::move(pending);
    state.submitted_ordinal = ordinal;
    state.owner = std::move(source);
    state.regular_remaining = frame_samples;
    state.rows = rows;
    state.lfe = lfe;
    return Status::ok;
}

JocBindingResult JocSceneBinding::bind(const JocSignalBlock& block) {
    auto& state = *state_;
    if (!state.owner) return {state.closed ? Status::end_of_stream : Status::need_metadata, {}};
    const auto& info = block.info();
    const auto& origin = state.owner->origin.owner;
    const bool at_tail = state.regular_remaining == 0;
    if (at_tail && !state.closed) return {Status::need_metadata, {}};
    auto& remaining = at_tail ? state.tail_remaining : state.regular_remaining;
    if (remaining == 0) return {Status::end_of_stream, {}};
    if (info.filter_tail != at_tail || info.epoch != origin.epoch ||
        info.sample_rate != origin.sample_rate || info.sample_count == 0 ||
        info.sample_count > remaining)
        return {Status::incompatible_audio, {}};
    const auto& last = state.last_audio;
    if (last && (info.profile != last->profile || info.timing != last->timing))
        return {Status::discontinuity, {}};
    if (!last && !fits_signal_interval(origin.start_sample, info.timing))
        return {Status::invalid_interval, {}};
    const auto next = last ? last->start_sample + last->sample_count
                           : origin.start_sample - info.timing.delay_samples;
    if (info.start_sample != next) return {Status::incompatible_audio, {}};
    if (last && info.boundary != JocSignalBoundary::continuous)
        return {Status::discontinuity, {}};
    if (auto status = match_audio(state.rows, state.lfe, block.row_count(), !block.lfe().empty()); status != Status::ok)
        return {status, {}};

    const auto end = next + info.sample_count;
    const auto update_end = std::ranges::lower_bound(state.updates, end, {}, &Pending::start);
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
    auto current = state.current;
    auto previous = state.previous;
    auto ordinal = state.delivered_ordinal;
    for (auto it = state.updates.begin(); it != update_end; ++it) {
        auto update = resolve(*it, current, ordinal);
        previous = current;
        current = update;
        ordinal = it->ordinal;
        frame->updates.push_back(std::move(update));
    }

    for (const auto& payload : frame->payloads) {
        if (!payload->coverage_end && (!state.prior_unknown_coverage ||
            payload->applies_at >= state.prior_unknown_coverage->applies_at))
            state.prior_unknown_coverage = payload;
    }
    std::erase_if(state.payloads, [end](const Source& payload) {
        return payload->applies_at < end && payload->coverage_end.value_or(payload->applies_at) <= end;
    });
    state.previous = std::move(previous);
    state.current = std::move(current);
    state.delivered_ordinal = ordinal;
    state.updates.erase(state.updates.begin(), update_end);
    if (!last) state.tail_remaining = info.timing.tail_samples;
    remaining -= info.sample_count;
    state.last_audio = info;
    return {Status::ok, std::move(frame)};
}

void JocSceneBinding::finish() noexcept { state_->closed = true; }
void JocSceneBinding::reset() noexcept { *state_ = {}; }

} // namespace ooa
