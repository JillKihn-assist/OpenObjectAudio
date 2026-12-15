// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/dts_uhd_xll.hpp>

#include <cmath>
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
} // namespace

DtsUhdSceneDecoder DtsUhdSceneDecoder::clone(std::uint64_t epoch) const {
    auto copy = *this;
    copy.epoch_ = epoch;
    return copy;
}

void DtsUhdSceneDecoder::reset() noexcept {
    objects_.reset();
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
    if (start_sample > std::numeric_limits<std::int64_t>::max() - frame.samples)
        return {"invalid_dts_uhd_scene_interval", {}, DtsUhdSceneStage::timeline};
    if (frame.interactive_limits) return {"unsupported_dts_uhd_interactive_limits", {}, DtsUhdSceneStage::metadata};
    if (frame.metadata.size() > 1) return {"unsupported_dts_uhd_multiple_metadata_chunks", {}, DtsUhdSceneStage::metadata};

    std::span<const std::uint8_t> metadata;
    if (!frame.metadata.empty()) metadata = frame.metadata.front().bytes;
    auto objects = objects_.parse(metadata, frame.sync_frame, frame.frame_duration);
    if (!objects) return {objects.error, {}, DtsUhdSceneStage::metadata};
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
    data.planes.reserve(audio.signals.size());
    struct Waveform {
        SignalId signal;
        bool referenced{};
    };
    std::map<std::pair<unsigned, unsigned>, Waveform> signals;
    for (auto& signal : audio.signals) {
        const SignalId id{1u + 256u * signal.chunk_index + signal.channel_index};
        signals[{signal.chunk_index, signal.channel_index}] = {id};
        data.planes.push_back({id, std::move(signal.pcm)});
    }

    data.elements.reserve(objects.sources.size());
    ObjectSmoothing smoothing;
    auto unbound = signals.size();
    for (const auto& source : objects.sources) {
        auto signal = signals.find({source.audio_chunk_index, source.waveform_index});
        if (signal == signals.end()) return {"missing_dts_uhd_object_waveform"};
        // TS 103 491 §7.8.7 and TS 103 584 §6.5.1: count each waveform
        // once and mix each active object's gain and trajectory separately.
        auto& waveform = signal->second;
        if (!waveform.referenced) {
            waveform.referenced = true;
            --unbound;
        }
        if (!source.active) continue;
        if (!source.smoothing_code) return {"unsupported_dts_uhd_object_smoothing"};

        MonoObject object;
        object.signal = waveform.signal;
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
        if (*source.smoothing_code)
            smoothing.emplace(element, smoothing_factor(*source.smoothing_code));
        data.elements.push_back({element, std::move(object)});
    }
    if (unbound) return {"unbound_dts_uhd_waveform"};

    auto scene = SceneFrame::create(data, std::move(smoothing), std::move(levels));
    if (!scene) return {"invalid_dts_uhd_scene"};
    epoch_ = epoch;
    next_sample_ = start_sample + frame.samples;
    return {.frame = std::move(scene.frame), .metadata = std::move(objects)};
}

} // namespace ooa
