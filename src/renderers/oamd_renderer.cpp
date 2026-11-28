// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <ear/dsp/gain_interpolator.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ooa {
namespace {
using Error = OamdRenderError;
using Matrix = oamd_render::Matrix;
using DSP = ear::dsp::LinearInterpMatrix;
using Source = std::shared_ptr<const JocBindingMetadata>;

// All slots in an OAMD update share the same activation and duration.
// The matrix rows stay in native slot order across every slice of the epoch.
struct Ramp {
    Matrix start, target;
    unsigned length{}, phase{}; // D+1 and the number of already consumed samples.
    bool has_event{};

    Matrix last() const {
        if (phase == length) return target;
        const float p = static_cast<float>(phase) * (1.0f / length);
        Matrix gains = start;
        for (std::size_t i = 0; i < gains.size(); ++i)
            for (std::size_t ch = 0; ch < gains[i].size(); ++ch)
                gains[i][ch] = (1 - p) * start[i][ch] + p * target[i][ch];
        return gains;
    }
    void apply(Matrix next, unsigned duration, OamdColdStart policy) {
        if (!has_event && policy == OamdColdStart::first_target) duration = 0;
        if (duration) start = last();
        target = std::move(next);
        length = duration + 1;
        phase = duration ? 0 : length;
        has_event = true;
    }
    void mix(const float* const* inputs, float* const* outputs, long begin, long end) {
        // Use local offsets for libear. Even negative preroll and large media
        // timestamps have the same small exact integral interpolation phase.
        const long ramp_end = std::min(end, begin + static_cast<long>(length - phase));
        if (begin < ramp_end) {
            // At the final sample write the exact endpoint with the constant
            // kernel. Floating multiplication by the reciprocal can round below 1.
            const long interior = ramp_end - (ramp_end - begin == length - phase);
            if (begin < interior)
                DSP::apply_interp(inputs, outputs, begin, interior, static_cast<long>(phase) + 1 - begin, 0,
                                  length, start, target);
            phase += static_cast<unsigned>(ramp_end - begin);
            begin = interior;
        }
        if (begin < end) DSP::apply_constant(inputs, outputs, begin, end, target);
    }
};

bool valid_event(const JocBoundUpdate& event, const std::vector<OamdSlot>& slots) {
    if (!event.source || event.source->native.program.slots != slots ||
        event.element_index >= event.source->native.elements.size())
        return false;
    const auto* element = std::get_if<OamdObjects>(&event.source->native.elements[event.element_index].data);
    if (!element || event.update_index >= element->updates.size()) return false;
    const auto& update = event.effective();
    return update.objects.size() == slots.size() && update.ramp_samples <= 2048 &&
           event.start_sample <= std::numeric_limits<std::int64_t>::max() - update.ramp_samples &&
           event.end_sample == event.start_sample + update.ramp_samples;
}

OamdRenderResult fail(Error error, std::optional<OamdRenderDiagnostic> diagnostic = {}) {
    return {error, {}, std::move(diagnostic)};
}
} // namespace

struct OamdRenderer::State {
    oamd_render::Target target;
    std::optional<OamdTargetScreen> screen;
    std::uint32_t rate;
    std::uint64_t epoch;
    OamdColdStart cold_start;
    Source owner;
    std::optional<std::int64_t> next;
    Ramp ramp;
    bool drained{};
};

OamdRenderer::OamdRenderer(std::unique_ptr<State> state) : state_(std::move(state)) {}
OamdRenderer::~OamdRenderer() = default;
OamdRenderProfile OamdRenderer::render_profile() const noexcept { return state_->target.profile; }

OamdRendererSetup OamdRenderer::create(OamdRenderConfig config) {
    if (!supports_profile(config.profile)) return {Error::unsupported_profile, {}};
    if (config.sample_rate == 0) return {Error::invalid_sample_rate, {}};
    auto target = oamd_render::qualify(std::move(config.target));
    if (!target) return {Error::invalid_layout, {}};
    target->profile = config.profile;
    if (config.screen) {
        const auto& s = *config.screen;
        if (!(s.width > 0 && s.height > 0) || !std::isfinite(s.bottom_left.x) ||
            !std::isfinite(s.bottom_left.y) || !std::isfinite(s.bottom_left.z) ||
            !std::isfinite(s.bottom_left.x + s.width) || !std::isfinite(s.bottom_left.z + s.height))
            return {Error::invalid_screen, {}};
    }
    if (const auto error = oamd_render::prepare_isf(*target, config.isf_matrices); error != Error::none)
        return {error, {}};
    auto state = std::make_unique<State>(State{
        std::move(*target), config.screen, config.sample_rate, config.epoch, config.cold_start, {}, {}, {}});
    return {Error::none, std::unique_ptr<OamdRenderer>(new OamdRenderer(std::move(state)))};
}

void OamdRenderer::drain() noexcept { state_->drained = true; }
void OamdRenderer::reset(std::uint64_t epoch) noexcept {
    state_->epoch = epoch;
    state_->owner.reset();
    state_->next.reset();
    state_->ramp = {};
    state_->drained = false;
}

OamdRenderResult OamdRenderer::process(const JocBoundFrame& frame) {
    auto& st = *state_;
    const auto& info = frame.audio.info();
    if (st.drained) return fail(Error::drained);
    if (info.epoch != st.epoch) return fail(Error::epoch_mismatch);
    if (info.sample_rate != st.rate) return fail(Error::sample_rate_mismatch);
    if (st.next && (*st.next != info.start_sample || info.boundary != JocSignalBoundary::continuous))
        return fail(Error::discontinuity);
    if (!frame.audio_owner || !info.sample_count ||
        info.start_sample > std::numeric_limits<std::int64_t>::max() - info.sample_count)
        return fail(Error::invalid_bound_frame);

    const auto& slots = frame.audio_owner->native.program.slots;
    if (st.owner && st.owner->native.program.slots != slots) return fail(Error::topology_change);
    if (slots.empty() || slots.size() != frame.audio_owner->slots.size())
        return fail(Error::invalid_bound_frame);
    std::vector<const float*> inputs;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const auto& binding = frame.audio_owner->slots[i];
        if (binding.slot != slots[i]) return fail(Error::invalid_bound_frame);
        std::span<const float> samples;
        if (const auto* row = std::get_if<JocRow>(&binding.source)) {
            if (row->index >= frame.audio.row_count()) return fail(Error::invalid_bound_frame);
            samples = frame.audio.row(row->index);
        } else {
            samples = frame.audio.lfe();
        }
        if (samples.size() != info.sample_count) return fail(Error::invalid_bound_frame);
        inputs.push_back(samples.data());
    }
    OamdRenderDiagnostic diagnostic;
    // The binding carries onsets separately from object updates. A standalone
    // unknown tool must remain observable even in a slice with no activation.
    std::vector<Source> sources = frame.payloads;
    if (frame.prior_unknown_coverage) sources.push_back(frame.prior_unknown_coverage);
    for (const auto& payload : sources) {
        if (const auto error = oamd_render::check_source(payload, diagnostic); error != Error::none)
            return fail(error, diagnostic);
        if (payload->native.program.slots != slots) return fail(Error::topology_change, diagnostic);
        const auto activation = std::max(info.start_sample, payload->applies_at);
        if (!st.ramp.has_event && !frame.current &&
            (frame.updates.empty() || frame.updates.front().start_sample > activation) &&
            std::ranges::none_of(payload->native.elements,
                                 [](const auto& el) { return std::holds_alternative<OamdObjects>(el.data); }))
            return fail(Error::missing_metadata, diagnostic);
    }
    const auto end = info.start_sample + info.sample_count;
    Ramp ramp = st.ramp;
    if (!st.next) ramp.target.assign(slots.size(), std::vector<float>(st.target.layout.size()));
    const auto activate = [&](const JocBoundUpdate& event) -> Error {
        diagnostic = {event.source, {}, {}, {}, {}};
        if (!valid_event(event, slots)) return Error::invalid_bound_frame;
        if (std::ranges::find(sources, event.source) == sources.end()) {
            if (const auto error = oamd_render::check_source(event.source, diagnostic); error != Error::none)
                return error;
        }
        Matrix next;
        if (const auto error = oamd_render::endpoint(st.target, st.screen, event, next, diagnostic);
            error != Error::none)
            return error;
        // Binding retains the latest unknown end in onset order. Advance its
        // slice-start marker to this event, even when both onsets share a buffer.
        Source uncertain = frame.prior_unknown_coverage;
        if (uncertain && uncertain->applies_at > event.start_sample) uncertain.reset();
        for (const auto& source : frame.payloads) {
            if (source->applies_at > event.start_sample) continue;
            if (!source->coverage_end) {
                if (!uncertain || source->applies_at >= uncertain->applies_at) uncertain = source;
            } else if (event.start_sample < *source->coverage_end) {
                if (const auto error =
                        oamd_render::compare_controls(st.target, st.screen, event, next, source, diagnostic);
                    error != Error::none)
                    return error;
            }
        }
        if (uncertain) {
            if (const auto error =
                    oamd_render::compare_controls(st.target, st.screen, event, next, uncertain, diagnostic);
                error != Error::none)
                return error;
        }
        ramp.apply(std::move(next), event.effective().ramp_samples, st.cold_start);
        return Error::none;
    };
    if (!st.next && frame.current) {
        const auto& current = *frame.current;
        if (current.start_sample >= info.start_sample) return fail(Error::invalid_bound_frame);
        if (const auto error = activate(current); error != Error::none) return fail(error, diagnostic);
        // Limit the difference before subtraction for a long-held past event.
        if (current.end_sample < info.start_sample)
            ramp.phase = ramp.length;
        else if (ramp.phase < ramp.length)
            ramp.phase = static_cast<unsigned>(info.start_sample - current.start_sample);
    }

    RenderedAudio out{
        {info.epoch, info.sample_rate, info.start_sample, info.sample_count, {}}, st.target.layout, {}};
    out.planes.assign(st.target.layout.size(), std::vector<float>(info.sample_count));
    std::vector<float*> outputs;
    for (auto& plane : out.planes) outputs.push_back(plane.data());
    std::int64_t cursor = info.start_sample;
    for (const auto& event : frame.updates) {
        if (event.start_sample < cursor || event.start_sample >= end) return fail(Error::invalid_bound_frame);
        ramp.mix(inputs.data(), outputs.data(), static_cast<long>(cursor - info.start_sample),
                 static_cast<long>(event.start_sample - info.start_sample));
        if (const auto error = activate(event); error != Error::none) return fail(error, diagnostic);
        cursor = event.start_sample;
    }
    ramp.mix(inputs.data(), outputs.data(), static_cast<long>(cursor - info.start_sample), info.sample_count);
    for (const auto& plane : out.planes)
        if (!std::ranges::all_of(plane, [](float x) { return std::isfinite(x); }))
            return fail(Error::numeric_overflow);
    st.owner = frame.audio_owner;
    st.next = end;
    st.ramp = std::move(ramp);
    return {Error::none, std::move(out), {}};
}
} // namespace ooa
