// SPDX-License-Identifier: Apache-2.0
#include "ooa/scene_frame.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <unordered_set>

namespace ooa {
namespace {

auto begin_sample(const ObjectMotion& motion) noexcept {
    return std::visit([](const auto& ramp) { return ramp.begin_sample; }, motion);
}

auto end_sample(const ObjectMotion& motion) noexcept {
    return std::visit([](const auto& ramp) { return ramp.end_sample; }, motion);
}

bool valid(const ObjectState& state) noexcept {
    return is_valid(state.position) && std::isfinite(state.gain) && state.gain >= 0.0;
}

bool valid(const AdmPolarState& state) noexcept {
    return is_valid(PolarPosition{state.azimuth, state.elevation, state.distance}) &&
           std::isfinite(state.gain) && state.gain >= 0.0;
}

bool valid_motion(const ObjectMotion& motion) noexcept {
    return std::visit([](const auto& ramp) {
        return ramp.begin_sample <= ramp.end_sample && valid(ramp.first) && valid(ramp.last);
    }, motion);
}

FrameError validate_object(const MonoObject& object, std::int64_t start, std::int64_t end) {
    if (!valid_motion(object.initial) || begin_sample(object.initial) > start)
        return FrameError::invalid_motion;
    auto active_end = end_sample(object.initial);
    auto previous_start = start;
    for (const auto& update : object.updates) {
        if (!valid_motion(update)) return FrameError::invalid_motion;
        const auto at = begin_sample(update);
        if (at <= previous_start || at < active_end || at >= end)
            return FrameError::conflicting_update;
        previous_start = at;
        active_end = end_sample(update);
    }
    return FrameError::none;
}

bool valid_blob(const NativeBlob& blob) noexcept {
    if (blob.format_namespace.empty() ||
        blob.bit_count > std::numeric_limits<std::uint64_t>::max() - blob.source_bit_offset)
        return false;
    const auto remaining = blob.bit_count % 8;
    const auto bytes = blob.bit_count / 8 + (remaining != 0);
    if (blob.bytes.size() != bytes) return false;
    return remaining == 0 || (blob.bytes.back() & ((1U << (8 - remaining)) - 1U)) == 0;
}

FrameError validate_frame(const SceneFrameData& data) {
    const auto& info = data.info;
    if (info.sample_rate == 0) return FrameError::invalid_sample_rate;
    if (info.sample_count == 0 ||
        info.start_sample > std::numeric_limits<std::int64_t>::max() - info.sample_count)
        return FrameError::invalid_interval;
    const auto valid_end = info.codec_valid.end.value_or(info.sample_count);
    if (info.codec_valid.begin.value_or(0) > valid_end || valid_end > info.sample_count)
        return FrameError::invalid_codec_range;

    std::unordered_set<SignalId> signals;
    for (const auto& plane : data.planes) {
        if (plane.id == SignalId{}) return FrameError::invalid_signal_id;
        if (!signals.insert(plane.id).second) return FrameError::duplicate_signal_id;
        if (plane.samples.size() != info.sample_count) return FrameError::invalid_pcm_length;
        if (!std::all_of(plane.samples.begin(), plane.samples.end(),
                         [](float sample) { return std::isfinite(sample); }))
            return FrameError::nonfinite_pcm;
    }

    std::unordered_set<ElementId> elements;
    for (const auto& element : data.elements) {
        if (element.id == ElementId{}) return FrameError::invalid_element_id;
        if (!elements.insert(element.id).second) return FrameError::duplicate_element_id;
        if (const auto* object = std::get_if<MonoObject>(&element.content)) {
            if (!signals.contains(object->signal)) return FrameError::unknown_signal;
            const auto error = validate_object(*object, info.start_sample, info.start_sample + info.sample_count);
            if (error != FrameError::none) return error;
        } else {
            const auto& bed = std::get<DirectSpeakers>(element.content);
            if (bed.signals.size() != bed.layout.size() ||
                !validate_layout(bed.layout, LayoutPurpose::source_description))
                return FrameError::invalid_bed;
            for (auto id : bed.signals)
                if (!signals.contains(id)) return FrameError::unknown_signal;
        }
    }
    for (const auto& blob : data.blobs)
        if (!valid_blob(blob)) return FrameError::invalid_blob;
    return FrameError::none;
}

// Subtraction in the unsigned domain preserves the full signed timestamp span.
double fraction(std::int64_t begin, std::int64_t end, std::int64_t sample) noexcept {
    if (sample >= end) return 1.0;
    if (sample <= begin) return 0.0;
    auto span = [begin](std::int64_t time) {
        return static_cast<std::uint64_t>(time) - static_cast<std::uint64_t>(begin);
    };
    return static_cast<double>(span(sample)) / static_cast<double>(span(end));
}

} // namespace

SceneFrameResult SceneFrame::create(const SceneFrameData& input) {
    const auto error = validate_frame(input);
    if (error != FrameError::none) return {error, {}};
    return {FrameError::none, std::shared_ptr<const SceneFrame>(new const SceneFrame(input))};
}

const SignalPlane* SceneFrame::plane(SignalId id) const noexcept {
    auto found = std::find_if(data_.planes.begin(), data_.planes.end(),
                              [id](const SignalPlane& p) { return p.id == id; });
    return found == data_.planes.end() ? nullptr : &*found;
}

const ObjectMotion& motion_at(const MonoObject& object, std::int64_t sample) noexcept {
    auto next = std::upper_bound(object.updates.begin(), object.updates.end(), sample,
                                 [](auto t, const auto& update) { return t < begin_sample(update); });
    return next == object.updates.begin() ? object.initial : *std::prev(next);
}

ObjectState sample_physical(const PhysicalRamp& ramp, std::int64_t sample) noexcept {
    const auto t = fraction(ramp.begin_sample, ramp.end_sample, sample);
    const auto& a = ramp.first.position;
    const auto& b = ramp.last.position;
    return {{std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t), std::lerp(a.z, b.z, t)},
            std::lerp(ramp.first.gain, ramp.last.gain, t)};
}

double gain_ramp_fraction(const AdmPolarRamp& ramp, std::int64_t sample) noexcept {
    return fraction(ramp.begin_sample, ramp.end_sample, sample);
}

} // namespace ooa
