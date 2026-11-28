// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include <numeric>
#ifdef OOA_HAVE_DECODER
#include <ooa/decoder_session.hpp>
#ifdef OOA_ETSI_HEADER
#include OOA_ETSI_HEADER
#endif
#endif

struct ooa_decoder {
#ifdef OOA_HAVE_DECODER
    std::unique_ptr<ooa::DecoderSession> session;
    uint32_t intent{};
    uint64_t epoch{}, cached_config{};
    std::vector<ooa_speaker> layout;
    std::vector<ooa_slot> slots;
    ooa_diagnostic adapter_error{};
#endif
};

namespace host {
#ifdef OOA_HAVE_DECODER
using namespace ooa;
namespace {
ooa_status public_status(DecoderStatus s) noexcept {
    switch (s) {
    case DecoderStatus::ok:
        return OOA_OK;
    case DecoderStatus::need_input:
        return OOA_NEED_INPUT;
    case DecoderStatus::need_output:
        return OOA_NEED_OUTPUT;
    case DecoderStatus::end:
        return OOA_END;
    case DecoderStatus::config_changed:
        return OOA_CONFIG_CHANGED;
    case DecoderStatus::invalid_argument:
        return OOA_INVALID_ARGUMENT;
    case DecoderStatus::invalid_state:
        return OOA_INVALID_STATE;
    case DecoderStatus::unsupported:
        return OOA_UNSUPPORTED;
    case DecoderStatus::binding_unresolved:
        return OOA_BINDING_UNRESOLVED;
    case DecoderStatus::corrupt:
        return OOA_CORRUPT;
    case DecoderStatus::truncated:
        return OOA_TRUNCATED;
    case DecoderStatus::limit_exceeded:
        return OOA_LIMIT_EXCEEDED;
    case DecoderStatus::dependency_error:
        return OOA_DEPENDENCY_ERROR;
    case DecoderStatus::out_of_memory:
        return OOA_OUT_OF_MEMORY;
    }
    return OOA_DEPENDENCY_ERROR;
}
bool time_in(const ooa_time& time, std::optional<DecoderTime>& out) {
    if (time.valid > 1 || time.reserved)
        return false;
    if (!time.valid)
        return true;
    if (time.time_base.num <= 0 || time.time_base.den <= 0)
        return false;
    auto gcd = std::gcd(time.time_base.num, time.time_base.den);
    out = DecoderTime{time.ticks, time.time_base.num / gcd, time.time_base.den / gcd};
    return true;
}
ooa_time time_out(const std::optional<DecoderTime>& time) {
    return time ? ooa_time{time->ticks, {time->num, time->den}, 1, 0} : ooa_time{};
}
ooa_payload_location payload_location(const std::optional<JocCarrierPayload>& selected,
                                      std::optional<uint64_t> error_bit) {
    if (!selected)
        return {};
    const auto& blob = selected->blob();
    const auto& bits = selected->payload.data;
    return {1,
            uint32_t(selected->region_index),
            blob.word_swapped,
            error_bit.has_value(),
            blob.source_byte_offset,
            blob.source_bit_offset + bits.start_bit,
            bits.bit_count,
            error_bit.value_or(0)};
}
void decoded_views(ooa_frame& f, const DecoderSessionFrame& decoded, uint32_t intent) {
    f.scene = decoded.base->scene;
    f.bound = decoded.bound;
    auto& v = f.info;
    fill_info(v, decoded.info);
    v.profile = f.bound ? OOA_OAMD_PROFILE : OOA_SCENE_PROFILE;
    v.intent = intent;
    v.source_known = 1;
    v.sequence = decoded.sequence;
    v.config_id = decoded.config_id;
    v.presentation_id = decoded.presentation_id;
    v.presentation_source_id = decoded.source_id;
    v.access_unit = decoded.base->access_unit;
    v.source_byte_offset = decoded.base->source_byte_offset;
    v.pts = time_out(decoded.media_time);
    v.dts = time_out(decoded.source_dts);
    v.source_pts = time_out(decoded.source_pts);
    v.base_decoded = 1;
    v.eac3_extension_type_a = decoded.base->eac3_extension_type_a;
    v.carrier_status = uint32_t(decoded.carrier);
    v.strict_wrapper = decoded.strict_wrapper;
    v.carrier_timing_known = decoded.carrier_timing.has_value();
    v.carrier_timing = uint32_t(decoded.carrier_timing.value_or(JocCarrierTiming::frame));
    v.downmix_known = decoded.downmix_config.has_value();
    v.downmix_config = decoded.downmix_config.value_or(0);
    const auto backend_option = [&](uint32_t kind, double parameter) {
        ooa_gain_view record{};
        record.kind = kind;
        record.linear = 1.0;
        record.parameter_known = 1;
        record.parameter = parameter;
        f.gains.push_back(record);
    };
    backend_option(OOA_GAIN_DRC_SCALE, decoded.base_options.drc_scale);
    backend_option(OOA_GAIN_TARGET_LEVEL, decoded.base_options.target_level);
    backend_option(OOA_GAIN_HEAVY_COMPRESSION, decoded.base_options.heavy_compr);
    v.joc_decoded = bool(decoded.inspect_parameters);
    v.oamd_decoded = bool(decoded.inspect_native);
    v.joc_error_known = decoded.inspect_joc_error.has_value();
    v.joc_error = uint32_t(decoded.inspect_joc_error.value_or(JocDecodeError::none));
    v.oamd_error_known = decoded.inspect_oamd_error.has_value();
    v.oamd_error = uint32_t(decoded.inspect_oamd_error.value_or(OamdError::none));
    v.inspect_joc_source = payload_location(decoded.inspect_joc_source, decoded.inspect_joc_error_bit);
    v.inspect_oamd_source = payload_location(decoded.inspect_oamd_source, decoded.inspect_oamd_error_bit);
    if (decoded.inspect_native && decoded.inspect_origin)
        inspect_source(f, decoded.inspect_native, *decoded.inspect_origin);
    const auto clip_record = [&] {
        ooa_gain_view record{};
        record.kind = OOA_GAIN_CLIP;
        record.policy = decoded.clip_gain_interpretation == JocClipGainInterpretation::encoded_downmix
                            ? OOA_CLIP_ENCODED_DOWNMIX
                            : OOA_CLIP_ETSI_103420;
        record.raw_x = decoded.clip_gain_x.value();
        record.raw_y = decoded.clip_gain_y.value();
        return record;
    };
    if (decoded.inspect_parameters)
        f.gains.push_back(clip_record());
    if (f.bound) {
        v.joc_decoded = v.oamd_decoded = v.signals_reconstructed = v.scene_bound = 1;
        const auto& audio = f.bound->audio.info();
        v.filter_tail = audio.filter_tail;
        v.delay_samples = audio.timing.delay_samples;
        v.tail_samples = audio.timing.tail_samples;
        v.signal_profile = uint32_t(audio.profile);
        if (audio.clip_gain && decoded.applied_clip_gain) {
            auto record = clip_record();
            record.applied = 1;
            record.linear = *decoded.applied_clip_gain;
            record.ramp_known = 1;
            record.start_linear = audio.clip_gain->start;
            record.begin_sample = f.scene->data().info.start_sample;
            record.end_sample = record.begin_sample + 256;
            f.gains.push_back(record);
        }
    }
    build_views(f);
}
void delivery_location(ooa_diagnostic& d, uint64_t au, uint64_t offset, int64_t sample) {
    d.stage = OOA_STAGE_HOST_DELIVERY;
    d.byte_known = d.au_known = d.sample_known = 1;
    d.access_unit = au;
    d.source_byte_offset = offset;
    d.sample = sample;
}
template <class F> ooa_status mutating(ooa_decoder* d, F call) {
    ooa_diagnostic context{};
    context.epoch = d->epoch;
    context.stage = OOA_STAGE_INPUT;
    try {
        return call(context);
    } catch (const std::bad_alloc&) {
        context.status = OOA_OUT_OF_MEMORY;
    } catch (...) {
        context.status = OOA_DEPENDENCY_ERROR;
    }
    context.message = context.stage == OOA_STAGE_HOST_DELIVERY ? "C frame or configuration delivery failed"
                                                               : "Decoder operation failed";
    d->adapter_error = context;
    return context.status;
}
} // namespace
#endif
ooa_status OOA_CALL decoder_create(const ooa_decoder_config* cfg, ooa_decoder** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_decoder_config c{};
    auto status = input(cfg, c, sizeof(uint32_t));
    if (status != OOA_OK)
        return status;
    if (c.required_flags || c.input_mode > OOA_BYTE_STREAM || c.intent > OOA_COMPLETE_SCENE ||
        c.clip_policy > OOA_CLIP_ETSI_103420)
        return OOA_UNSUPPORTED;
#ifdef OOA_HAVE_DECODER
    return guarded([&]() -> ooa_status {
        auto handle = std::make_unique<ooa_decoder>();
        DecoderSessionConfig config{
            DecoderInputMode(c.input_mode), DecoderIntent(c.intent), c.epoch, c.presentation_source_id,
            c.clip_policy == OOA_CLIP_ETSI_103420 ? JocClipGainInterpretation::etsi_103420
                                                  : JocClipGainInterpretation::encoded_downmix};
        std::optional<DecoderTables> tables;
#ifdef OOA_ETSI_HEADER
        using namespace etsi_ts103420;
        tables = DecoderTables{{joc_huff_code_coarse_generic, joc_huff_code_fine_generic,
                                joc_huff_code_coarse_coeff_sparse, joc_huff_code_fine_coeff_sparse,
                                joc_huff_code_5ch_pos_index_sparse, joc_huff_code_7ch_pos_index_sparse},
                               prot64};
#endif
        auto [s, ptr] = DecoderSession::create(config, tables);
        if (!ptr)
            return public_status(s);
        handle->session = std::move(ptr);
        handle->epoch = c.epoch;
        handle->intent = c.intent;
        *out = handle.release();
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
void OOA_CALL decoder_destroy(ooa_decoder* d) noexcept { delete d; }
ooa_status OOA_CALL decoder_push(ooa_decoder* d, const ooa_input* in, uint64_t* consumed) noexcept {
    if (!consumed)
        return OOA_INVALID_ARGUMENT;
    *consumed = 0;
    if (!d)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    if (d->adapter_error.status)
        return OOA_INVALID_STATE;
    ooa_input i{};
    auto status = input(in, i, OOA_END_FIELD(ooa_input, epoch));
    if (status != OOA_OK)
        return status;
    if (i.required_flags)
        return OOA_UNSUPPORTED;
    if (!i.bytes || !i.byte_count || i.byte_count > PTRDIFF_MAX || i.offset_known > 1)
        return OOA_INVALID_ARGUMENT;
    if (i.offset_known && i.struct_size < OOA_END_FIELD(ooa_input, source_byte_offset))
        return OOA_ABI_MISMATCH;
    DecoderInput arg{{i.bytes, size_t(i.byte_count)}, i.epoch};
    if (i.offset_known)
        arg.byte_offset = i.source_byte_offset;
    if (!time_in(i.pts, arg.pts) || !time_in(i.dts, arg.dts))
        return OOA_INVALID_ARGUMENT;
    return mutating(d, [&](ooa_diagnostic& context) {
        context.byte_known = arg.byte_offset.has_value();
        context.source_byte_offset = arg.byte_offset.value_or(0);
        auto result = d->session->push(arg);
        *consumed = result.consumed_bytes;
        return public_status(result.status);
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL decoder_receive(ooa_decoder* d, ooa_frame** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    if (!d)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    if (d->adapter_error.status)
        return OOA_INVALID_STATE;
    return mutating(d, [&](ooa_diagnostic& context) -> ooa_status {
        auto result = d->session->receive();
        if (result.status == DecoderStatus::config_changed) {
            const auto& cfg = *d->session->pending_config();
            if (d->cached_config != cfg.config_id) {
                delivery_location(context, cfg.access_unit, cfg.byte_offset, cfg.start_sample);
                d->layout.clear();
                for (const auto& sp : cfg.base_layout)
                    d->layout.push_back(speaker(sp));
                d->slots.clear();
                for (const auto& slot : cfg.slots)
                    d->slots.push_back(slot_identity(slot));
                d->cached_config = cfg.config_id;
            }
        }
        if (result.status != DecoderStatus::ok)
            return public_status(result.status);
        context.epoch = result.frame->info.epoch;
        delivery_location(context, result.frame->base->access_unit, result.frame->base->source_byte_offset,
                          result.frame->info.start_sample);
        auto f = std::make_unique<ooa_frame>();
        decoded_views(*f, *result.frame, d->intent);
        *out = f.release();
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL decoder_finish(ooa_decoder* d) noexcept {
    if (!d)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    return d->adapter_error.status ? OOA_INVALID_STATE : public_status(d->session->finish());
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL decoder_reset(ooa_decoder* d, uint64_t epoch) noexcept {
    if (!d)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    return mutating(d, [&](ooa_diagnostic&) {
        auto s = public_status(d->session->reset(epoch));
        if (s == OOA_OK) {
            d->epoch = epoch;
            d->cached_config = 0;
            d->adapter_error = {};
        }
        return s;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL decoder_accept_config(ooa_decoder* d, uint64_t id, uint64_t epoch) noexcept {
    if (!d)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    if (d->adapter_error.status)
        return OOA_INVALID_STATE;
    return mutating(d, [&](ooa_diagnostic&) {
        auto s = public_status(d->session->accept_config(id, epoch));
        if (s == OOA_OK)
            d->epoch = epoch;
        return s;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL decoder_pending_config(const ooa_decoder* d, ooa_stream_config* out) noexcept {
    if (!d || !out)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    const auto* c = d->session->pending_config();
    if (d->adapter_error.status || !c)
        return OOA_INVALID_STATE;
    ooa_stream_config v{};
    v.config_id = c->config_id;
    v.epoch = d->epoch;
    v.access_unit = c->access_unit;
    v.source_byte_offset = c->byte_offset;
    v.start_sample = c->start_sample;
    v.pts = time_out(c->media_time);
    v.sample_rate = c->sample_rate;
    v.presentation_source_id = c->source_id;
    v.presentation_id = c->presentation_id;
    v.profile = c->signal_profile ? OOA_OAMD_PROFILE : OOA_SCENE_PROFILE;
    v.max_block_samples = c->max_frame_samples;
    v.signal_count = c->signal_count;
    v.element_count = c->element_count;
    v.speakers = array(d->layout);
    v.slots = d->slots.data();
    v.slot_count = d->slots.size();
    v.downmix_known = c->downmix_config.has_value();
    v.downmix_config = c->downmix_config.value_or(0);
    v.signal_profile_known = c->signal_profile.has_value();
    v.signal_profile = uint32_t(c->signal_profile.value_or(JocSignalProfile::unshifted));
    if (c->signal_timing) {
        v.delay_samples = c->signal_timing->delay_samples;
        v.tail_samples = c->signal_timing->tail_samples;
    }
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL decoder_diagnostic(const ooa_decoder* d, ooa_diagnostic* out) noexcept {
    if (!d || !out)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DECODER
    if (d->adapter_error.status)
        return output(out, d->adapter_error);
    auto& g = d->session->diagnostic();
    ooa_diagnostic v{};
    v.status = public_status(g.status);
    v.stage = uint32_t(g.stage);
    v.detail = g.detail;
    v.epoch = g.epoch;
    v.byte_known = g.byte_offset.has_value();
    v.source_byte_offset = g.byte_offset.value_or(0);
    v.bit_known = g.bit_offset.has_value();
    v.source_bit_offset = g.bit_offset.value_or(0);
    v.au_known = g.access_unit.has_value();
    v.access_unit = g.access_unit.value_or(0);
    v.sample_known = g.sample.has_value();
    v.sample = g.sample.value_or(0);
    if (g.backend) {
        v.backend_known = 1;
        v.backend_stage = uint32_t(g.backend->stage);
        v.backend_status = uint32_t(g.backend->status);
        v.backend_detail = g.backend->detail;
    }
    v.message = g.status == DecoderStatus::ok ? "OK" : "Decoder stage failed";
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}
} // namespace host
