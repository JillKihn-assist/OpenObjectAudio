// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/dts_uhd_xll.hpp>

#include "uhd_fields.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <utility>

namespace ooa {

namespace {
// Independent fit to the four-decimal grid in TS 103 491 §5.2.2.7.
// Rounding after the fit reproduces all 32 transmitted coefficients.
double smoothing_factor(unsigned index) {
    return std::round(9999.88 * std::tanh(0.154755 * index)) / 10000.0;
}

// TS 103 491 §7.5.1. A missing entry inherits the next larger one.
// The bitstream orders the four layout classes from largest to smallest.
std::vector<OutputGain> presentation_gains(const DtsUhdScaleCodes& codes, DtsUhdScale scale) {
    const double origin = scale == DtsUhdScale::table_25 ? -25.0 : -19.0;
    std::vector<OutputGain> gains{{2, 1}, {5, 1}, {7, 1}, {11, 1}};
    double gain = 1;
    for (std::size_t i = 0; i < codes.size(); ++i) {
        if (codes[i]) gain = std::pow(10.0, (origin + *codes[i]) / 20.0);
        gains[codes.size() - 1 - i].gain = gain;
    }
    return gains;
}
// The HOA decoder normalizes over the entire basis. Even an empty
// matrix row is part of that basis, as defined by §7.8.11.18.
SceneElement adapt_hoa(const DtsUhdHoa& field, std::span<const std::span<const float>> waveforms,
                       unsigned period, std::vector<SignalPlane>& planes) {
    HoaScene scene;
    const unsigned rows = (field.order + 1) * (field.order + 1);
    scene.components.reserve(rows);
    std::vector<double> sum(waveforms.front().size());
    for (unsigned acn = 0; acn < rows; ++acn) {
        const SignalId id{65537u + 256u * field.object_id + acn};
        scene.components.push_back(hoa_acn_component(id, acn));
        std::fill(sum.begin(), sum.end(), 0.0);
        for (auto& term : field.terms) {
            if (term.acn != acn) continue;
            const auto samples = waveforms[term.input];
            for (std::size_t i = 0; i < samples.size(); ++i)
                sum[i] += term.coefficient * samples[i];
        }
        auto& pcm = planes.emplace_back(SignalPlane{id, {}}).samples;
        pcm.resize(sum.size());
        std::size_t i = 0;
        for (double gain : field.gains) {
            const auto end = i + period;
            for (; i < end; ++i) pcm[i] = static_cast<float>(sum[i] * gain);
        }
    }
    return {ElementId{1u + 256u * field.object_id}, std::move(scene)};
}
} // namespace

DtsUhdSceneDecoder DtsUhdSceneDecoder::clone(std::uint64_t epoch) const {
    auto copy = *this;
    copy.epoch_ = epoch;
    return copy;
}

void DtsUhdSceneDecoder::reset() noexcept {
    readers_.clear();
    participating_ = 0;
    next_sample_.reset();
}

DtsUhdSceneResult DtsUhdSceneDecoder::decode(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                              std::int64_t start_sample) {
    return read(frame, epoch, start_sample, false);
}

DtsUhdSceneResult DtsUhdSceneDecoder::inspect_unscaled(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                                        std::int64_t start_sample) {
    return read(frame, epoch, start_sample, true);
}

std::string_view DtsUhdSceneDecoder::read_metadata(const DtsUhdDirectory& frame, DtsUhdSceneResult& result) {
    const auto count = frame.presentations.size();
    if (!count || count > 32 || (!frame.sync_frame && readers_.size() != count))
        return "invalid_dts_uhd_presentation_count";

    // §6.4.9: number only the selectable presentations. The wire mask
    // already enumerates all dependencies needed for the selected mix.
    for (unsigned i = 0; i < count; ++i)
        if (frame.presentations[i].selectable) result.selectable_mask |= 1u << i;
    const auto all = UINT32_MAX >> (32 - count);
    auto read_mask = all;
    if (selected_.none()) {
        auto candidates = count == 1 ? 1u : result.selectable_mask;
        for (auto ordinal = ordinal_.value_or(0); candidates && ordinal; --ordinal)
            candidates &= candidates - 1;
        if (!candidates) return "unsupported_dts_uhd_presentation";
        const auto index = static_cast<unsigned>(std::countr_zero(candidates));
        result.presentation_index = index;
        read_mask = result.presentation_mask = (1u << index) | frame.presentations[index].dependencies;
    } else if (ordinal_) {
        return "unsupported_dts_uhd_presentation";
    }

    if (frame.sync_frame) {
        participating_ = 0;
        readers_.clear();
        readers_.reserve(count);
        for (unsigned i = 0; i < count; ++i) readers_.emplace_back(selected_, width_, new_points_);
    }

    // Table 6-2: the directory already verified chunk extents and CRCs.
    // Null, export and reserved chunks do not carry object definitions.
    std::array<std::vector<dts::ObjectChunk>, 32> chunks;
    const bool filter = selected_.any() && count > 1;
    for (const auto& chunk : frame.metadata) {
        if (!chunk.bytes.empty() && chunk.bytes.front() != 1) continue;
        BitReader bits(chunk.bytes);
        unsigned index;
        if (auto error = dts::object_header(bits, index); !error.empty()) return error;
        if (index >= count) return "invalid_dts_uhd_presentation_index";
        const auto bit = 1u << index;
        if (!(read_mask & bit)) continue;
        auto& object = chunks[index].emplace_back();
        if (auto error = object.unpack(bits); !error.empty()) return error;
        if (filter) {
            for (auto id : object.packed())
                if (selected_[id]) participating_ |= bit;
        }
    }

    auto& objects = result.metadata;
    std::bitset<256> registered;
    for (unsigned i = 0; i < count; ++i) {
        if (!(read_mask & (1u << i))) continue;
        // An ID can first appear in a predictive AU. Keep the predictor
        // and scale table ready for that AP, but publish only the directory
        // until it participates. Errors in unrelated payloads stay local.
        const bool waiting = filter && !(participating_ & (1u << i));
        if (!frame.sync_frame && !readers_[i].state_ && !waiting)
            return "unsupported_dts_uhd_late_presentation";
        std::optional<std::uint32_t> mask;
        if (result.presentation_index) {
            const auto& top = frame.presentations[*result.presentation_index];
            if (top.explicit_lists & (1u << i)) mask = top.object_masks[i];
        }
        DtsUhdObjectFrame part;
        if (frame.sync_frame || readers_[i].state_)
            part = readers_[i].parse_chunks(chunks[i], frame.sync_frame, frame.frame_duration,
                                             frame.presentations[i].selectable, mask, !waiting);
        for (const auto& chunk : chunks[i]) {
            if (waiting || chunk.directory_only)
                for (auto id : chunk.packed()) result.catalogue_ids.set(id);
        }
        if (waiting) continue;
        if (!part) return part.error;

        // IDs are stream-wide. Multiple point sources of one object and
        // several different objects using the same waveform are both valid.
        std::bitset<256> ids;
        for (auto& source : part.sources) {
            ids.set(source.object_id);
            source.presentation_index = i;
        }
        for (auto& field : part.hoa) {
            ids.set(field.object_id);
            field.presentation_index = i;
        }
        for (auto& group : part.groups) {
            ids.set(group.id);
            group.presentation_index = i;
        }
        if ((registered & ids).any()) return "duplicate_dts_uhd_object";
        registered |= ids;
        if ((selected_ & ids).any()) result.presentation_mask |= 1u << i;
        // §7.5.1: visit in increasing wire order. A participating AP
        // with explicit scaling supersedes the preceding table.
        if (!(result.presentation_mask & (1u << i))) {
            part.presentation_scale.reset();
            part.studios.clear();
        } else if (!part.studios.empty()) {
            part.studios.front().presentation_index = i;
        }
        if (!objects) {
            objects = std::move(part);
        } else {
            if (part.presentation_scale) objects.presentation_scale = part.presentation_scale;
            objects.studios.insert(objects.studios.end(), part.studios.begin(), part.studios.end());
            if (objects.index_width != part.index_width) objects.index_width = DtsUhdIndexWidth::automatic;
            std::move(part.sources.begin(), part.sources.end(), std::back_inserter(objects.sources));
            std::move(part.hoa.begin(), part.hoa.end(), std::back_inserter(objects.hoa));
            std::move(part.groups.begin(), part.groups.end(), std::back_inserter(objects.groups));
        }
    }
    if ((registered & result.catalogue_ids).any()) return "duplicate_dts_uhd_object";
    objects.duration_ticks = frame.frame_duration;
    return {};
}

DtsUhdSceneResult DtsUhdSceneDecoder::read(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                            std::int64_t start_sample, bool inspect_unscaled) {
    // Only a completely bound frame can supply predictive state.
    const auto expected = std::exchange(next_sample_, std::nullopt);
    if (!frame.sync_frame && (epoch != epoch_ || expected != start_sample))
        return {"dts_uhd_scene_sync_required", {}, DtsUhdSceneStage::timeline};
    // TS 103 491 §§6.4.6.9, 7.8.11.21. Metadata is sampled on the FTOC
    // clock. Only the bound scene is expressed in decoded PCM samples.
    if (!frame.clock_rate ||
        (frame.sample_rate != frame.clock_rate && frame.sample_rate != 2ull * frame.clock_rate))
        return {"unsupported_dts_uhd_object_clock", {}, DtsUhdSceneStage::timeline};
    const auto samples_per_tick = frame.sample_rate / frame.clock_rate;
    if (std::uint64_t{frame.frame_duration} * samples_per_tick != frame.samples ||
        start_sample > std::numeric_limits<std::int64_t>::max() - frame.samples)
        return {"invalid_dts_uhd_scene_interval", {}, DtsUhdSceneStage::timeline};
    if (frame.interactive_limits) return {"unsupported_dts_uhd_interactive_limits", {}, DtsUhdSceneStage::metadata};
    DtsUhdSceneResult result;
    if (const auto error = read_metadata(frame, result); !error.empty())
        return {error, {}, DtsUhdSceneStage::metadata};
    const auto& objects = result.metadata;
    std::vector<OutputGain> levels;
    if (objects.presentation_scale && !inspect_unscaled) {
        if (scale_ == DtsUhdScale::strict)
            return {"unsupported_dts_uhd_presentation_scale", {}, DtsUhdSceneStage::metadata};
        levels = presentation_gains(*objects.presentation_scale, scale_);
    }
    auto audio = decode_dts_uhd_xll(frame);
    if (!audio) return {audio.error, {}, DtsUhdSceneStage::audio};

    // TS 103 491 Table 4-2: a navigation index identifies an XLL channel
    // within the logical audio chunk, independently of chunk packing order.
    SceneFrameData data;
    data.info = {epoch, audio.sample_rate, start_sample, audio.frames, {}};
    result.waveform_count = static_cast<unsigned>(audio.signals.size());
    struct Waveform {
        SignalId signal;
        std::span<const float> pcm;
        bool referenced{};
    };
    std::map<std::pair<unsigned, unsigned>, Waveform> signals;
    for (const auto& signal : audio.signals) {
        const SignalId id{1u + 256u * signal.chunk_index + signal.channel_index};
        signals[{signal.chunk_index, signal.channel_index}] = {id, signal.pcm};
    }

    data.elements.reserve(objects.sources.size() + objects.hoa.size());
    ObjectSmoothing smoothing;
    GainHistoryResets resets;
    auto unbound = signals.size();
    // A point and a sound field may both reference the same raw XLL
    // waveform. Count it only once, even when one object is inactive.
    const auto bind = [&](unsigned chunk, unsigned index) -> const Waveform* {
        const auto it = signals.find({chunk, index});
        if (it == signals.end()) return nullptr;
        if (!std::exchange(it->second.referenced, true)) --unbound;
        return &it->second;
    };
    for (const auto& source : objects.sources) {
        const auto* waveform = bind(source.audio_chunk_index, source.waveform_index);
        if (!waveform) return {"missing_dts_uhd_object_waveform"};
        if (!source.active) continue;
        if (!source.smoothing_code) return {"unsupported_dts_uhd_object_smoothing"};

        MonoObject object;
        object.signal = waveform->signal;
        for (const auto& point : source.points) {
            // TS 103 584 §§5.2.1, 5.2.4: azimuth increases to the right.
            // The target changes at the tick. Smoothing applies after
            // panning, independently on each speaker of the chosen layout.
            if (point.radius != 1.0) return {"unsupported_dts_uhd_object_radius"};
            const auto position = to_cartesian({-point.azimuth_degrees, point.elevation_degrees, point.radius});
            // All positions of a mono object share the same EMA coefficient.
            // A missing point contributes zero target gain while its previous
            // contribution decays. Dropping the element would cut off the decay.
            const ObjectState state{*position, point.active ? point.gain : 0.0};
            const auto at = start_sample + point.tick_offset * samples_per_tick;
            const PhysicalRamp step{at, at, state, state};
            if (point.tick_offset == 0) object.initial = step;
            else object.updates.emplace_back(step);
        }
        const ElementId element{1u + 256u * source.object_id + source.source_index};
        if (*source.smoothing_code) {
            smoothing.emplace(element, smoothing_factor(*source.smoothing_code));
            if (source.registration_offset) resets.insert(element);
        }
        data.elements.push_back({element, std::move(object)});
    }
    std::vector<SignalPlane> harmonics;
    for (const auto& field : objects.hoa) {
        std::array<std::span<const float>, 32> inputs;
        for (unsigned ch = 0; ch < field.waveform_count; ++ch) {
            const auto* waveform = bind(field.audio_chunk_index, field.first_waveform + ch);
            if (!waveform) return {"missing_dts_uhd_object_waveform"};
            inputs[ch] = waveform->pcm;
        }
        if (field.active)
            data.elements.push_back(adapt_hoa(field, std::span(inputs).first(field.waveform_count),
                                              512 * samples_per_tick, harmonics));
    }
    // Other presentations may own the remaining waveforms in this XLL
    // frame. Keep the selected planes in stream order with their wire IDs.
    const auto all = UINT32_MAX >> (32 - frame.presentations.size());
    if (unbound && (result.presentation_mask == all || frame.presentations.size() == 1) &&
        std::ranges::none_of(readers_, [](const auto& reader) { return reader.skipped_.any(); }))
        return {"unbound_dts_uhd_waveform"};
    data.planes.reserve(audio.signals.size() + harmonics.size());
    for (auto& signal : audio.signals) {
        const auto& wave = signals.at({signal.chunk_index, signal.channel_index});
        if (wave.referenced || selected_.any()) data.planes.push_back({wave.signal, std::move(signal.pcm)});
    }

    std::move(harmonics.begin(), harmonics.end(), std::back_inserter(data.planes));
    auto scene = SceneFrame::create(data, std::move(smoothing), std::move(levels), std::move(resets));
    if (!scene) return {"invalid_dts_uhd_scene"};
    epoch_ = epoch;
    next_sample_ = start_sample + frame.samples;
    result.frame = std::move(scene.frame);
    return result;
}

} // namespace ooa
