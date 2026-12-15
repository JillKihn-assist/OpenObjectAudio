// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_DTS_UHD
#include "../dts/framer.hpp"
#include <ooa/dts_uhd_scene.hpp>
#include <bitset>
#if defined(OOA_HAVE_DTS) || defined(OOA_HAVE_DTS_CORE)
#include <ooa/dts_scene.hpp>
#endif
#ifdef OOA_HAVE_DTS_CORE
#include "../dts/core.hpp"
#endif
#ifdef OOA_HAVE_DTS_LBR
#include "../dts/lbr.hpp"
#endif

struct UhdStream {
    ooa::DtsUhdDirectoryProbe directory;
    ooa::DtsUhdSceneDecoder decoder;
};

struct ooa_dts_reader {
    ooa_dts_reader(const ooa_dts_config& c, std::bitset<256> selected)
        : packets(c.input_mode == OOA_ACCESS_UNIT), epoch(c.epoch), origin(c.source_byte_offset), sample(c.start_sample) {
        switch (c.presentation) {
        case OOA_DTS_UHD_OBJECTS:
            uhd.emplace(UhdStream{{}, ooa::DtsUhdSceneDecoder(selected)});
            break;
#ifdef OOA_HAVE_DTS_LBR
        case OOA_DTS_NATIVE_EXPRESS_V1: express.emplace(); break;
#endif
#ifdef OOA_HAVE_DTS
        case OOA_DTS_AUTO: dca.emplace(ooa::DtsPresentation::automatic); break;
        case OOA_DTS_COMPATIBILITY_BED: dca.emplace(ooa::DtsPresentation::compatibility_bed); break;
        case OOA_DTS_HD_MODE1_V1: dca.emplace(ooa::DtsPresentation::hd_mode1_v1); break;
        case OOA_DTS_HD_OBJECTS_V1:
            dca.emplace(c.required_flags == OOA_DTS_HD_EXPANDED_SOURCES ? ooa::DtsPresentation::hd_expanded_sources
                                                                        : ooa::DtsPresentation::hd_objects_v1);
            break;
#endif
#ifdef OOA_HAVE_DTS_CORE
        case OOA_DTS_NATIVE_CORE_V1: native.emplace(ooa::dts::CoreDecoder::Output::core); break;
        case OOA_DTS_NATIVE_XLL_CORE_V1: native.emplace(ooa::dts::CoreDecoder::Output::xll); break;
        case OOA_DTS_NATIVE_HD_OBJECTS_V1: native.emplace(ooa::dts::CoreDecoder::Output::objects); break;
        case OOA_DTS_NATIVE_FIXED_HEIGHTS_V1: native.emplace(ooa::dts::CoreDecoder::Output::fixed_heights); break;
        case OOA_DTS_NATIVE_ES_V1: native.emplace(ooa::dts::CoreDecoder::Output::es); break;
#if defined(OOA_HAVE_DTS_X96) && defined(OOA_HAVE_DTS_VQ)
        case OOA_DTS_NATIVE_96_24_V1: native.emplace(ooa::dts::CoreDecoder::Output::x96); break;
#endif
#ifdef OOA_HAVE_DTS_HRA
        case OOA_DTS_NATIVE_HRA_V1: native.emplace(ooa::dts::CoreDecoder::Output::hra); break;
#endif
#endif
        }
    }

    ooa_dts_reader(const ooa_dts_reader& source, uint64_t new_epoch)
        : phase(source.phase), packets(source.packets), framer(source.framer.checkpoint()),
#ifdef OOA_HAVE_DTS_LBR
          express(source.express),
#endif
#ifdef OOA_HAVE_DTS_CORE
          native(source.native), rate(source.rate), roles(source.roles),
#endif
          epoch(new_epoch), origin(source.origin), bytes(source.bytes), au(source.au), sample(source.sample) {
        if (source.uhd)
            uhd.emplace(UhdStream{source.uhd->directory, source.uhd->decoder.clone(new_epoch)});
    }

    enum class Phase { initial, feeding, draining };
    Phase phase{};
    bool packets{};
    ooa::dts::Framer framer;
    std::optional<UhdStream> uhd;
#ifdef OOA_HAVE_DTS_LBR
    std::optional<ooa::dts::LbrDecoder> express;
#endif
#ifdef OOA_HAVE_DTS
    std::optional<ooa::DtsDecoder> dca;
#endif
#ifdef OOA_HAVE_DTS_CORE
    std::optional<ooa::dts::CoreDecoder> native;
#endif
#if defined(OOA_HAVE_DTS) || defined(OOA_HAVE_DTS_CORE)
    ooa::DtsPcmResult decode(std::span<const uint8_t> packet, [[maybe_unused]] bool preroll = false) {
#ifdef OOA_HAVE_DTS_LBR
        if (express) return express->decode(packet);
#endif
#ifdef OOA_HAVE_DTS
#ifdef OOA_HAVE_DTS_CORE
        if (native) return native->decode(packet);
#endif
        return preroll ? dca->preroll(packet) : dca->decode(packet);
#else
        return native->decode(packet);
#endif
    }

    uint32_t rate{};
    std::vector<ooa::SpeakerRole> roles;
#endif
    uint64_t epoch{}, origin{}, bytes{}, au{};
    int64_t sample{};
    ooa_diagnostic diagnostic{};
};
#else
struct ooa_dts_reader {};
#endif

namespace host {
#ifdef OOA_HAVE_DTS_UHD
namespace {
using Phase = ooa_dts_reader::Phase;

// Decoder diagnostics are null-terminated literals with static lifetime.
ooa_status fail(ooa_dts_reader& r, ooa_status status, uint32_t stage,
                const char* message, uint64_t offset) noexcept {
    auto& d = r.diagnostic;
    d.status = status;
    d.stage = stage;
    d.epoch = r.epoch;
    d.message = message;
    // Preroll precedes the supplied timeline. Its packet has no declared
    // source offset, AU number or sample position.
    if (r.phase == Phase::initial) return status;
    d.au_known = d.sample_known = 1;
    d.access_unit = r.au;
    d.sample = r.sample;
    if (offset <= UINT64_MAX - r.origin) {
        d.byte_known = 1;
        d.source_byte_offset = r.origin + offset;
    }
    return status;
}

ooa_status framing_error(ooa_dts_reader& r, std::string_view error, uint64_t offset) {
    const auto code = error.starts_with("truncated_") ? OOA_TRUNCATED
                    : error.starts_with("unsupported_") ? OOA_UNSUPPORTED : OOA_CORRUPT;
    return fail(r, code, OOA_STAGE_FRAMING, error.data(), offset);
}

#if defined(OOA_HAVE_DTS) || defined(OOA_HAVE_DTS_CORE)
ooa_status channel_error(ooa_dts_reader& r, const ooa::DtsPcmResult& pcm) {
    using enum ooa::DtsDecodeFailure;
    const auto offset = r.bytes + pcm.error_offset;
    const auto* reason = pcm.error.data();
    switch (pcm.failure) {
    case framing: return framing_error(r, pcm.error, offset);
    case unsupported: return fail(r, OOA_UNSUPPORTED, OOA_STAGE_BASE, reason, offset);
    case heights: return fail(r, OOA_CORRUPT, OOA_STAGE_RECONSTRUCTION, reason, offset);
    case unsupported_heights: return fail(r, OOA_UNSUPPORTED, OOA_STAGE_RECONSTRUCTION, reason, offset);
    case backend: return fail(r, OOA_DEPENDENCY_ERROR, OOA_STAGE_BASE, reason, offset);
    case allocation: return fail(r, OOA_OUT_OF_MEMORY, OOA_STAGE_BASE, reason, offset);
    default: return fail(r, OOA_CORRUPT, OOA_STAGE_BASE, reason, offset);
    }
}
#endif

ooa_status deliver(ooa_dts_reader& r, std::shared_ptr<const ooa::SceneFrame> scene,
                   ooa_dts_info metadata, uint32_t intent, ooa_frame** out) {
    auto frame = std::make_unique<ooa_frame>();
    frame->scene = std::move(scene);
    auto& info = frame->info;
    fill_info(info, frame->scene->data().info);
    info.profile = OOA_SCENE_PROFILE;
    info.intent = intent;
    info.base_decoded = info.source_known = info.scene_bound = 1;
    info.sequence = info.access_unit = r.au;
    info.source_byte_offset = r.origin + r.bytes;
    frame->dts = metadata;
    build_views(*frame);
    ++r.au;
    r.sample += info.sample_count;
    r.bytes += metadata.access_unit_bytes;
    *out = frame.release();
    return OOA_OK;
}

ooa_status decode_unit(ooa_dts_reader& r, std::span<const uint8_t> packet,
                       const ooa::DtsUhdDirectory& directory, ooa_frame** out) {
    if (packet.size() > UINT64_MAX - r.origin - r.bytes)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "DTS byte offset overflow", r.bytes);
    ooa_dts_info metadata{};
    metadata.access_unit_bytes = static_cast<uint32_t>(packet.size());
    const auto record = [&](unsigned id, bool active) {
        const auto bit = UINT32_C(1) << (id % 32);
        metadata.available_ids[id / 32] |= bit;
        if (active) metadata.active_ids[id / 32] |= bit;
    };
    if (r.uhd) {
        if (r.sample > INT64_MAX - directory.samples)
            return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "DTS sample clock overflow", r.bytes);
        auto scene = r.uhd->decoder.decode(directory, r.epoch, r.sample);
        if (!scene) {
            using Stage = ooa::DtsUhdSceneStage;
            const auto stage = scene.stage == Stage::audio ? OOA_STAGE_BASE :
                               scene.stage == Stage::metadata ? OOA_STAGE_CARRIER :
                               scene.stage == Stage::timeline ? OOA_STAGE_TIMELINE : OOA_STAGE_BINDING;
            const auto code = scene.error.starts_with("unsupported_") ? OOA_UNSUPPORTED :
                              scene.stage == Stage::binding ? OOA_BINDING_UNRESOLVED : OOA_CORRUPT;
            return fail(r, code, stage, scene.error.data(), r.bytes);
        }
        metadata.profile = OOA_DTS_UHD_XLL;
        for (const auto& source : scene.metadata.sources) record(source.object_id, source.active);
        for (const auto& group : scene.metadata.groups) record(group.id, group.active);
        return deliver(r, std::move(scene.frame), metadata, OOA_COMPLETE_SCENE, out);
    }
#if defined(OOA_HAVE_DTS) || defined(OOA_HAVE_DTS_CORE)
    auto pcm = r.decode(packet);
    if (!pcm) return channel_error(r, pcm);
    // One epoch uses one sample clock and one speaker assignment.
    if (r.au && (r.rate != pcm.sample_rate || r.roles != pcm.speakers))
        return fail(r, OOA_UNSUPPORTED, OOA_STAGE_TIMELINE, "DTS format changed within epoch", r.bytes);
    if (r.sample > INT64_MAX - pcm.frames)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "DTS sample clock overflow", r.bytes);
    auto scene = ooa::bind_dts_scene(pcm, r.epoch, r.sample);
    if (!scene)
        return fail(r, OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, "DTS scene binding failed", r.bytes);

    metadata.profile = static_cast<uint32_t>(pcm.profile);
    metadata.standard_heights = pcm.standard_heights;
    metadata.compatibility_fallback = pcm.compatibility_fallback;
    metadata.hd_fold = static_cast<uint32_t>(pcm.hd_fold);
    metadata.hd_declarations = pcm.hd_declarations;
    metadata.hd_position_mask = pcm.hd_position_mask;
    if (pcm.hd_static_fields) metadata.hd_au_flags |= OOA_DTS_HD_STATIC_FIELDS;
    if (pcm.hd_core_residual) metadata.hd_au_flags |= OOA_DTS_HD_CORE_RESIDUAL;
    for (const auto& object : pcm.objects) record(object.index, true);
    if (r.au == 0) {
        r.roles = std::move(pcm.speakers);
        r.rate = pcm.sample_rate;
    }
    const auto intent = pcm.objects.empty() ? OOA_BASE_AUDIO : OOA_COMPLETE_SCENE;
    return deliver(r, std::move(scene.frame), metadata, intent, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status process(ooa_dts_reader& r, std::span<const uint8_t> input, uint32_t* consumed,
                   ooa_frame** out) noexcept {
    const bool finish = input.empty();
    if (r.diagnostic.status != OOA_OK || (r.phase == Phase::draining && !finish)) return OOA_INVALID_STATE;
    r.phase = finish ? Phase::draining : Phase::feeding;
    const auto status = guarded([&]() -> ooa_status {
        ooa::DtsUhdDirectory directory;
        if (r.packets) {
            if (finish) return OOA_END;
            *consumed = static_cast<uint32_t>(input.size());
            if (r.uhd) {
                auto parsed = r.uhd->directory.probe_frame(input, true);
                if (parsed.status != ooa::DtsProbeStatus::frame_ready)
                    return framing_error(r, parsed.error, r.bytes);
                if (parsed.consumed_bytes != input.size())
                    return framing_error(r, "trailing_dts_uhd_data", r.bytes + parsed.consumed_bytes);
                directory = std::move(parsed.frame);
            }
            return decode_unit(r, input, directory, out);
        }
        const auto chunk = r.uhd ? r.framer.read_uhd(input, r.uhd->directory, directory)
                                 : finish ? r.framer.finish() : r.framer.push(input);
        if (consumed) *consumed = static_cast<uint32_t>(chunk.consumed_bytes);
        switch (chunk.status) {
        case ooa::DtsProbeStatus::need_more: return OOA_NEED_INPUT;
        case ooa::DtsProbeStatus::end: return OOA_END;
        case ooa::DtsProbeStatus::error: return framing_error(r, chunk.error, chunk.byte_offset);
        case ooa::DtsProbeStatus::frame_ready: return decode_unit(r, chunk.unit, directory, out);
        }
        return OOA_DEPENDENCY_ERROR;
    });
    if (status < 0 && r.diagnostic.status == OOA_OK)
        return fail(r, status, OOA_STAGE_HOST_DELIVERY, "DTS worker failed", r.bytes);
    return status;
}
} // namespace
#endif

ooa_status OOA_CALL dts_create(const ooa_dts_config* config, ooa_dts_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_DTS_UHD
    ooa_dts_config c{};
    if (auto status = input(config, c, sizeof(uint32_t)); status != OOA_OK) return status;
    if (c.required_flags && c.required_flags != OOA_DTS_SELECT_OBJECTS &&
        !(c.required_flags == OOA_DTS_HD_EXPANDED_SOURCES && c.presentation == OOA_DTS_HD_OBJECTS_V1))
        return OOA_UNSUPPORTED;
    if (c.input_mode > OOA_BYTE_STREAM || c.presentation > OOA_DTS_NATIVE_EXPRESS_V1)
        return OOA_INVALID_ARGUMENT;
#ifndef OOA_HAVE_DTS
    if (c.presentation < OOA_DTS_NATIVE_CORE_V1 && c.presentation != OOA_DTS_UHD_OBJECTS) return OOA_UNSUPPORTED;
#endif
#ifndef OOA_HAVE_DTS_CORE
    if (c.presentation >= OOA_DTS_NATIVE_CORE_V1) return OOA_UNSUPPORTED;
#else
#if !defined(OOA_HAVE_DTS_X96) || !defined(OOA_HAVE_DTS_VQ)
    if (c.presentation == OOA_DTS_NATIVE_96_24_V1) return OOA_UNSUPPORTED;
#endif
#ifndef OOA_HAVE_DTS_HRA
    if (c.presentation == OOA_DTS_NATIVE_HRA_V1) return OOA_UNSUPPORTED;
#endif
#ifndef OOA_HAVE_DTS_LBR
    if (c.presentation == OOA_DTS_NATIVE_EXPRESS_V1) return OOA_UNSUPPORTED;
#endif
#endif
    std::bitset<256> selected;
    if (c.required_flags == OOA_DTS_SELECT_OBJECTS) {
        if (c.presentation != OOA_DTS_UHD_OBJECTS) return OOA_UNSUPPORTED;
        if (c.struct_size < OOA_END_FIELD(ooa_dts_config, object_ids)) return OOA_ABI_MISMATCH;
        if (!c.object_count || c.object_count > OOA_DTS_MAX_OBJECT_IDS) return OOA_INVALID_ARGUMENT;
        for (uint32_t i = 0; i < c.object_count; ++i) {
            const auto id = c.object_ids[i];
            if (selected[id]) return OOA_INVALID_ARGUMENT;
            selected.set(id);
        }
    } else if (c.object_count) {
        return OOA_INVALID_ARGUMENT;
    }
    return guarded([&]() -> ooa_status {
        *out = new ooa_dts_reader(c, selected);
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL dts_destroy(ooa_dts_reader* reader) noexcept { delete reader; }

ooa_status OOA_CALL dts_preroll(ooa_dts_reader* reader, const uint8_t* bytes, uint32_t count) noexcept {
#if defined(OOA_HAVE_DTS) || defined(OOA_HAVE_DTS_CORE)
    if (!reader || !bytes || !count) return OOA_INVALID_ARGUMENT;
    if (reader->uhd) return OOA_UNSUPPORTED;
    if (reader->phase != Phase::initial || reader->diagnostic.status != OOA_OK) return OOA_INVALID_STATE;
    const auto status = guarded([&]() -> ooa_status {
        const auto pcm = reader->decode({bytes, count}, true);
        return pcm ? OOA_OK : channel_error(*reader, pcm);
    });
    if (status < 0 && reader->diagnostic.status == OOA_OK)
        return fail(*reader, status, OOA_STAGE_BASE, "DTS preroll failed", 0);
    return status;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_push(ooa_dts_reader* reader, const uint8_t* bytes, uint32_t count,
                             uint32_t* consumed, ooa_frame** out) noexcept {
    if (out) *out = nullptr;
    if (consumed) *consumed = 0;
#ifdef OOA_HAVE_DTS_UHD
    if (!reader || !out || !consumed || !bytes || !count) return OOA_INVALID_ARGUMENT;
    return process(*reader, {bytes, count}, consumed, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_finish(ooa_dts_reader* reader, ooa_frame** out) noexcept {
    if (out) *out = nullptr;
#ifdef OOA_HAVE_DTS_UHD
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    return process(*reader, {}, nullptr, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_reset(ooa_dts_reader* reader, uint64_t epoch, int64_t sample, uint64_t offset) noexcept {
#ifdef OOA_HAVE_DTS_UHD
    if (!reader) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DTS
    if (reader->dca) reader->dca->reset();
#endif
#ifdef OOA_HAVE_DTS_CORE
    if (reader->native) reader->native->reset();
#endif
#ifdef OOA_HAVE_DTS_LBR
    if (reader->express) reader->express->reset();
#endif
    if (reader->uhd) {
        reader->uhd->directory.reset();
        reader->uhd->decoder.reset();
    }
    reader->framer.reset();
    reader->phase = Phase::initial;
    reader->diagnostic = {};
    reader->epoch = epoch;
    reader->origin = offset;
    reader->sample = sample;
    reader->au = reader->bytes = 0;
    return OOA_OK;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_clone(const ooa_dts_reader* reader, uint64_t new_epoch, ooa_dts_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_DTS_UHD
    if (!reader) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_DTS
    if (reader->dca) return OOA_UNSUPPORTED;
#endif
    if (reader->phase == Phase::draining || reader->diagnostic.status != OOA_OK) return OOA_INVALID_STATE;
    return guarded([&]() -> ooa_status {
        *out = new ooa_dts_reader(*reader, new_epoch);
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_diagnostic(const ooa_dts_reader* reader, ooa_diagnostic* out) noexcept {
#ifdef OOA_HAVE_DTS_UHD
    if (!reader) return OOA_INVALID_ARGUMENT;
    return output(out, reader->diagnostic);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_frame_info(const ooa_frame* frame, ooa_dts_info* out) noexcept {
    if (!frame || !out) return OOA_INVALID_ARGUMENT;
    if (!frame->dts.access_unit_bytes) return OOA_NOT_FOUND;
    return output(out, frame->dts);
}
} // namespace host
