// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>
#include "oamd_mix.hpp"
#include "../truehd_oamd.hpp"

#include <algorithm>
#include <cmath>
#include <deque>

namespace ooa {
using Error = OamdRenderError;

struct TruehdRenderer::State {
    std::shared_ptr<const oamd_render::Target> target;
    std::optional<OamdTargetScreen> screen;
    OamdColdStart cold_start;
    std::uint64_t epoch;
    TruehdDecoder decoder{TruehdPresentation::fourth};
    struct Event {
        std::uint64_t start, byte_offset;
        unsigned duration;
        oamd_render::Matrix gains;
    };
    // Both coded offsets are bounded by 2047 samples. Keep only the
    // endpoints ahead of the playhead, never the originating payloads.
    std::deque<Event> pending;
    oamd_render::Ramp ramp;
    std::string_view failure;
    std::uint64_t error_offset{};
    Error render_error{};

    TruehdRenderResult fail(std::size_t consumed, std::uint64_t offset, std::string_view reason) noexcept {
        failure = reason;
        error_offset = offset;
        return {TruehdStatus::error, consumed, offset, reason, render_error};
    }

    std::string_view schedule(const TruehdPcmResult& au) {
        if (au.uninterpreted_extra) return "uninterpreted_extra";
        if (!au.oamd) return {};
        const auto& frame = au.oamd->frame;
        const auto& config = au.oamd->config;
        if (!config.sample_offset) return "missing_oamd_offset";
        if (config.duration) return "unsupported_oamd_duration";
        OamdRenderDiagnostic diagnostic;
        render_error = oamd_render::check_source(frame, diagnostic);
        if (render_error != Error::none) return "invalid_oamd_source";
        const auto [objects, error] = detail::truehd_objects(frame);
        if (!objects) return error;

        // The OAMD decoder resolved block and divergence references in coded
        // order. Require the same predecessor in presentation time. All past
        // activations precede this AU since both offsets are nonnegative.
        for (const auto& update : objects->updates) {
            const auto start = au.output_sample + *config.sample_offset + update.start_sample;
            if (!pending.empty() && start <= pending.back().start) return "conflicting_oamd_time";
            oamd_render::Matrix gains;
            render_error = oamd_render::calculate(*target, screen, frame, update, frame, gains, diagnostic);
            if (render_error != Error::none) return "oamd_endpoint";
            pending.push_back({start, au.byte_offset, update.ramp_samples, std::move(gains)});
        }
        return {};
    }

    void render(const TruehdPcmResult& au, TruehdRenderResult& result) {
        result.epoch = epoch;
        result.output_sample = au.output_sample;
        result.frames = au.frames;
        result.channels = static_cast<unsigned>(target->layout.size());
        if (ramp.target.empty()) ramp.target.assign(au.channels, std::vector<float>(result.channels));

        std::array<std::array<float, 40>, TruehdPcmResult::max_channels> samples;
        std::array<const float*, TruehdPcmResult::max_channels> inputs;
        std::array<float*, 16> outputs;
        // ch_assign is already applied. The decoder verified each OAMD slot
        // against this presentation's column, including bed and ISF identities.
        for (unsigned ch = 0; ch < au.channels; ++ch) {
            for (unsigned i = 0; i < au.frames; ++i)
                samples[ch][i] = static_cast<float>(au.pcm[i * au.channels + ch]) * 0x1p-23f;
            inputs[ch] = samples[ch].data();
        }
        for (unsigned ch = 0; ch < result.channels; ++ch) outputs[ch] = result.planes[ch].data();

        long begin = 0;
        const auto mix_until = [&](long end) {
            if (begin == end) return;
            oamd_render::mix(inputs.data(), outputs.data(), begin, end, ramp.length, ramp.phase,
                             ramp.start, ramp.target);
            ramp.advance(begin, end);
            begin = end;
        };
        while (!pending.empty() && pending.front().start < au.output_sample + au.frames) {
            auto& event = pending.front();
            mix_until(static_cast<long>(event.start - au.output_sample));
            ramp.apply(std::move(event.gains), event.duration, cold_start);
            pending.pop_front();
        }
        mix_until(au.frames);
    }
};

TruehdRenderer::TruehdRenderer(std::unique_ptr<State> state) : state_(std::move(state)) {}
TruehdRenderer::~TruehdRenderer() = default;

TruehdRendererSetup TruehdRenderer::create(OamdRenderConfig config) {
    if (config.sample_rate != 48000) return {Error::invalid_sample_rate, {}};
    auto [error, target] = oamd_render::setup(config);
    if (error != Error::none) return {error, {}};
    auto state = std::make_unique<State>();
    state->target = std::make_shared<const oamd_render::Target>(std::move(*target));
    state->screen = config.screen;
    state->cold_start = config.cold_start;
    state->epoch = config.epoch;
    return {Error::none, std::unique_ptr<TruehdRenderer>(new TruehdRenderer(std::move(state)))};
}

TruehdRenderResult TruehdRenderer::push(std::span<const std::uint8_t> bytes) {
    auto& st = *state_;
    if (!st.failure.empty()) return {TruehdStatus::error, 0, st.error_offset, st.failure, st.render_error};
    const auto au = st.decoder.push(bytes);
    TruehdRenderResult result{au.status, au.consumed_bytes, au.byte_offset, au.error};
    if (au.status != TruehdStatus::unit_ready) return result;
    if (const auto reason = st.schedule(au); !reason.empty())
        return st.fail(au.consumed_bytes, au.byte_offset, reason);
    st.render(au, result);
    for (unsigned ch = 0; ch < result.channels; ++ch) {
        const auto* first = result.planes[ch].data();
        if (!std::all_of(first, first + result.frames, [](float v) { return std::isfinite(v); })) {
            st.render_error = Error::numeric_overflow;
            return st.fail(au.consumed_bytes, au.byte_offset, "numeric_overflow");
        }
    }
    return result;
}

TruehdRenderResult TruehdRenderer::finish() noexcept {
    auto& st = *state_;
    if (!st.failure.empty()) return {TruehdStatus::error, 0, st.error_offset, st.failure, st.render_error};
    const auto end = st.decoder.finish();
    if (end.status == TruehdStatus::error) return {end.status, 0, end.byte_offset, end.error};
    if (!st.pending.empty()) return st.fail(0, st.pending.front().byte_offset, "oamd_update_out_of_range");
    if (!st.ramp.has_event) return st.fail(0, end.byte_offset, "missing_embedded_oamd");
    return {end.status, 0, end.byte_offset};
}

void TruehdRenderer::reset(std::uint64_t epoch) noexcept {
    auto& st = *state_;
    st.epoch = epoch;
    st.decoder.reset();
    st.pending.clear();
    st.ramp = {};
    st.failure = {};
    st.render_error = Error::none;
}

std::unique_ptr<TruehdRenderer> TruehdRenderer::clone(std::uint64_t epoch) const {
    auto copy = std::make_unique<State>(*state_);
    copy->epoch = epoch;
    return std::unique_ptr<TruehdRenderer>(new TruehdRenderer(std::move(copy)));
}
} // namespace ooa
