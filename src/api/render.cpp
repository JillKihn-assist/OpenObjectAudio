// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include <ooa/oamd_renderer.hpp>
#ifdef OOA_ISF_HEADER
#include OOA_ISF_HEADER
#endif

struct ooa_renderer {
    ooa::SpeakerLayout layout;
    uint32_t profile{};
    uint64_t epoch{};
    bool failed{}, drained{};
    ooa_diagnostic diagnostic{};
#ifdef OOA_HAVE_RENDERER
    std::unique_ptr<ooa::EarRenderer> scene;
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
    std::unique_ptr<ooa::OamdRenderer> native;
#endif
};

namespace host {
using namespace ooa;
namespace {
ooa_status target(const ooa_render_config& c, SpeakerLayout& result) {
    if (c.layout == OOA_LAYOUT_CUSTOM)
        return speakers(c.speakers, result);
    if (c.speakers.count)
        return OOA_INVALID_ARGUMENT;
    switch (c.layout) {
    case OOA_STEREO:
        result = make_layout(LayoutPreset::stereo);
        break;
    case OOA_5_1:
        result = make_layout(LayoutPreset::surround_5_1);
        break;
    case OOA_5_1_2_TOP_FRONT:
        result = make_layout(LayoutPreset::itu_2_5_0);
        break;
    case OOA_5_1_2_TOP_SIDE:
        result = make_layout(LayoutPreset::surround_5_1_2_top_side);
        break;
    case OOA_7_1_2_TOP_SIDE:
        result = make_layout(LayoutPreset::surround_7_1_2_top_side);
        break;
#ifdef OOA_HAVE_OAMD_RENDERER
    case OOA_7_1:
        result = make_oamd_layout(OamdLayout::surround_7_1);
        break;
    case OOA_5_1_4:
        result = make_oamd_layout(OamdLayout::surround_5_1_4);
        break;
    case OOA_7_1_4:
        result = make_oamd_layout(OamdLayout::surround_7_1_4);
        break;
    case OOA_9_1_6:
        result = make_oamd_layout(OamdLayout::surround_9_1_6);
        break;
#endif
    default:
        return OOA_UNSUPPORTED;
    }
    return OOA_OK;
}
ooa_status map(RenderError e) {
    switch (e) {
    case RenderError::none:
        return OOA_OK;
    case RenderError::invalid_layout:
    case RenderError::invalid_sample_rate:
    case RenderError::sample_rate_mismatch:
    case RenderError::epoch_mismatch:
        return OOA_INVALID_ARGUMENT;
    case RenderError::discontinuity:
    case RenderError::drained:
        return OOA_INVALID_STATE;
    case RenderError::backend_failure:
    case RenderError::numeric_overflow:
        return OOA_DEPENDENCY_ERROR;
    default:
        return OOA_UNSUPPORTED;
    }
}
ooa_status map(OamdRenderError e) {
    switch (e) {
    case OamdRenderError::none:
        return OOA_OK;
    case OamdRenderError::invalid_sample_rate:
    case OamdRenderError::invalid_screen:
    case OamdRenderError::epoch_mismatch:
    case OamdRenderError::sample_rate_mismatch:
    case OamdRenderError::invalid_bound_frame:
    case OamdRenderError::invalid_isf_matrix:
        return OOA_INVALID_ARGUMENT;
    case OamdRenderError::drained:
    case OamdRenderError::discontinuity:
        return OOA_INVALID_STATE;
    case OamdRenderError::numeric_overflow:
        return OOA_DEPENDENCY_ERROR;
    default:
        return OOA_UNSUPPORTED;
    }
}
void native_detail(ooa_diagnostic& out, const OamdRenderDiagnostic& g) {
    out.element_known = g.element_index.has_value();
    out.element_index = g.element_index.value_or(0);
    out.slot_known = g.slot_index.has_value();
    out.slot_index = g.slot_index.value_or(0);
    out.origin_known = g.property_origin.has_value();
    out.property_origin = uint32_t(g.property_origin.value_or(OamdOrigin::signalled));
    if (g.source) {
        const auto& origin = g.source->origin;
        out.byte_known = out.au_known = out.bit_known = 1;
        out.access_unit = origin.access_unit;
        out.source_byte_offset = origin.source_byte_offset;
        out.source_bit_offset = origin.source_bit_offset;
    }
    if (g.native_issue) {
        out.issue_known = 1;
        out.native_issue = uint32_t(g.native_issue->issue);
        out.issue_bit = g.native_issue->bit;
    }
}
ooa_render_result render_result(const ooa_renderer* r) {
    ooa_render_result result{};
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r && r->native) {
        result.native_profile_known = 1;
        result.native_profile = static_cast<uint32_t>(r->native->render_profile());
    }
#endif
    return result;
}
} // namespace

ooa_status OOA_CALL renderer_create(const ooa_render_config* cfg, ooa_renderer** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    return guarded([&]() -> ooa_status {
        ooa_render_config c{};
        auto s = input(cfg, c, OOA_END_FIELD(ooa_render_config, layout));
        if (s != OOA_OK)
            return s;
        if (c.required_flags || c.profile > OOA_OAMD_PROFILE)
            return OOA_UNSUPPORTED;
        s = validate_native_selection(c, c.profile == OOA_OAMD_PROFILE);
        if (s != OOA_OK)
            return s;
        if (!c.sample_rate || c.screen_known > 1 || c.cold_start_first_target > 1)
            return OOA_INVALID_ARGUMENT;
        if (c.screen_known && c.struct_size < OOA_END_FIELD(ooa_render_config, screen_height))
            return OOA_ABI_MISMATCH;
        auto r = std::make_unique<ooa_renderer>();
        r->epoch = c.epoch;
        r->profile = c.profile;
        s = target(c, r->layout);
        if (s != OOA_OK)
            return s;
        if (!validate_layout(r->layout))
            return OOA_INVALID_ARGUMENT;
        if (c.profile == OOA_SCENE_PROFILE) {
#ifdef OOA_HAVE_RENDERER
            if (c.screen_known || c.cold_start_first_target)
                return OOA_UNSUPPORTED;
            auto setup = EarRenderer::create(r->layout, c.sample_rate, c.epoch);
            if (!setup.renderer)
                return map(setup.error);
            r->scene = std::move(setup.renderer);
#else
            return OOA_UNSUPPORTED;
#endif
        } else {
#ifdef OOA_HAVE_OAMD_RENDERER
            OamdRenderConfig config{r->layout, c.sample_rate, c.epoch};
            if (c.native_profile_known)
                config.profile = static_cast<OamdRenderProfile>(c.native_profile);
            if (c.screen_known)
                config.screen =
                    OamdTargetScreen{{c.screen_bottom_left.x, c.screen_bottom_left.y, c.screen_bottom_left.z},
                                     c.screen_width,
                                     c.screen_height};
            if (c.cold_start_first_target)
                config.cold_start = OamdColdStart::first_target;
#ifdef OOA_ISF_HEADER
            config.isf_matrices = etsi_ts103190::isf_matrices;
#endif
            auto setup = OamdRenderer::create(config);
            if (!setup.renderer)
                return map(setup.error);
            r->native = std::move(setup.renderer);
#else
            return OOA_UNSUPPORTED;
#endif
        }
        *out = r.release();
        return OOA_OK;
    });
}
void OOA_CALL renderer_destroy(ooa_renderer* r) noexcept { delete r; }
ooa_status OOA_CALL renderer_speaker(const ooa_renderer* r, uint32_t i, ooa_speaker_view* out) noexcept {
    if (!r || i >= r->layout.size())
        return OOA_INVALID_ARGUMENT;
    return output(out, ooa_speaker_view{0, 0, 0, speaker(r->layout[i])});
}
ooa_status OOA_CALL renderer_process(ooa_renderer* r, const ooa_frame* f, const ooa_audio_buffer* buffer,
                                     ooa_render_result* out) noexcept {
    auto result = render_result(r);
    auto s = output(out, result);
    if (s != OOA_OK)
        return s;
    if (!r || !f)
        return OOA_INVALID_ARGUMENT;
    if (r->failed || r->drained)
        return OOA_INVALID_STATE;
    if (f->info.profile != r->profile)
        return OOA_UNSUPPORTED;
    ooa_audio_buffer b{};
    s = input(buffer, b, OOA_END_FIELD(ooa_audio_buffer, planes));
    if (s != OOA_OK)
        return s;
    if (b.channel_count != r->layout.size())
        return OOA_INVALID_ARGUMENT;
    result.required_frames = f->info.sample_count;
    if (b.frame_capacity < result.required_frames) {
        output(out, result);
        return OOA_BUFFER_TOO_SMALL;
    }
    if (!b.planes)
        return OOA_INVALID_ARGUMENT;
    for (uint32_t ch = 0; ch < b.channel_count; ++ch) {
        const auto stride = b.sample_strides ? b.sample_strides[ch] : 1;
        if (!b.planes[ch] || !stride || result.required_frames > PTRDIFF_MAX / sizeof(float) / stride)
            return OOA_INVALID_ARGUMENT;
    }
    ooa_diagnostic diagnostic{};
    diagnostic.stage = r->profile == OOA_SCENE_PROFILE ? OOA_STAGE_SCENE_RENDER : OOA_STAGE_OAMD_RENDER;
    diagnostic.epoch = r->epoch;
    diagnostic.sample_known = 1;
    diagnostic.sample = f->info.start_sample;
    s = guarded([&]() -> ooa_status {
        std::optional<RenderedAudio> audio;
#ifdef OOA_HAVE_RENDERER
        if (r->scene) {
            auto v = r->scene->process(*f->scene);
            diagnostic.detail = int32_t(v.error);
            if (!v.audio)
                return map(v.error);
            audio = std::move(v.audio);
        }
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
        if (r->native) {
            auto v = r->native->process(*f->bound);
            diagnostic.detail = int32_t(v.error);
            if (v.diagnostic)
                native_detail(diagnostic, *v.diagnostic);
            if (!v.audio)
                return map(v.error);
            audio = std::move(v.audio);
        }
#endif
        if (!audio)
            return OOA_UNSUPPORTED;
        for (size_t ch = 0; ch < audio->planes.size(); ++ch) {
            const auto stride = b.sample_strides ? b.sample_strides[ch] : 1;
            const auto& pcm = audio->planes[ch];
            if (stride == 1)
                std::copy(pcm.begin(), pcm.end(), b.planes[ch]);
            else
                for (size_t i = 0; i < pcm.size(); ++i)
                    b.planes[ch][i * stride] = pcm[i];
        }
        result.committed_frames = result.output_frames = result.required_frames;
        result.start_sample = f->info.start_sample;
        result.epoch = f->info.epoch;
        result.codec_valid = f->info.codec_valid;
        result.filter_tail = f->info.filter_tail;
        return output(out, result);
    });
    diagnostic.status = s;
    diagnostic.message = s == OOA_OK ? "OK" : "Renderer could not process this frame";
    r->diagnostic = diagnostic;
    r->failed = s == OOA_DEPENDENCY_ERROR || s == OOA_OUT_OF_MEMORY;
    return s;
}
ooa_status OOA_CALL renderer_drain(ooa_renderer* r, ooa_render_result* out) noexcept {
    auto result = render_result(r);
    auto s = output(out, result);
    if (s != OOA_OK)
        return s;
    if (!r)
        return OOA_INVALID_ARGUMENT;
    if (r->failed)
        return OOA_INVALID_STATE;
#ifdef OOA_HAVE_RENDERER
    if (r->scene)
        r->scene->drain();
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r->native)
        r->native->drain();
#endif
    r->drained = true;
    result.epoch = r->epoch;
    output(out, result);
    return OOA_END;
}
ooa_status OOA_CALL renderer_reset(ooa_renderer* r, uint64_t epoch) noexcept {
    if (!r)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_RENDERER
    if (r->scene)
        r->scene->reset(epoch);
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r->native)
        r->native->reset(epoch);
#endif
    r->epoch = epoch;
    r->failed = r->drained = false;
    r->diagnostic = {};
    return OOA_OK;
}
ooa_status OOA_CALL renderer_diagnostic(const ooa_renderer* r, ooa_diagnostic* out) noexcept {
    return r ? output(out, r->diagnostic) : OOA_INVALID_ARGUMENT;
}
} // namespace host
