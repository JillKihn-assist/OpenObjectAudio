// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#include <bit>
#include <cmath>

#ifdef OOA_HAVE_AC4_ASF
#include "../ac4/asf_decoder.hpp"
#include "../ac4/pcm.hpp"
#include "../ac4/presentation.hpp"
#include "../renderers/allocentric.hpp"
#include "../renderers/speaker_label.hpp"
#include <array>
#include <utility>
#endif

struct ooa_ac4_reader {
    ooa_ac4_config config{};
    ooa_diagnostic diagnostic{};
#ifdef OOA_HAVE_AC4_ASF
    ooa::ac4::AsfDecoder decoder;
    std::vector<uint8_t> partial;
    std::vector<float> samples;
    std::vector<ooa_ac4_object_update> updates;
    std::vector<ooa_ac4_zone> zones;
    std::vector<double> divergence;
    struct Pending {
        ooa_ac4_block block;
        std::vector<ooa::ac4::ObjectUpdate> updates;
    };
    std::vector<Pending> pending;
    ooa_ac4_block source{}; // First transmission identity, before codec lookahead.
    uint64_t offset{}, units{};
    int64_t position{};
    bool ended{};
#endif

    void configure(ooa_ac4_config c) noexcept {
        config = c;
#ifdef OOA_HAVE_AC4_ASF
        decoder.set_allow_hfr((c.required_flags & OOA_AC4_HFR) != 0);
        decoder.set_bind_zones((c.required_flags & OOA_AC4_BIND_ZONES) != 0);
        decoder.set_bind_divergence((c.required_flags & OOA_AC4_BIND_DIVERGENCE) != 0);
#endif
    }
};

namespace host {
namespace {
constexpr uint32_t selector_flags = OOA_AC4_PRESENTATION_INDEX | OOA_AC4_PRESENTATION_ID;
constexpr uint32_t channel_flags = OOA_AC4_ASF_MULTICHANNEL | OOA_AC4_ASF_SEVEN_CHANNELS;
constexpr uint32_t direct_options = OOA_AC4_BIND_OAMD | OOA_AC4_DIRECT_QMF;
constexpr uint32_t spatial_options = OOA_AC4_BIND_ZONES | OOA_AC4_BIND_DIVERGENCE;
constexpr uint32_t ajoc_full = OOA_AC4_AJOC_OBJECTS | OOA_AC4_AJOC_WET | OOA_AC4_AJOC_ADAPTIVE;
constexpr uint32_t ajoc_objects = ajoc_full | OOA_AC4_AJOC_ADAPTIVE_CORE;
constexpr uint32_t ajoc_options = OOA_AC4_AJOC_RATES | OOA_AC4_AJOC_QIN_ORDER;
constexpr uint32_t ajoc_flags = OOA_AC4_AJOC_CORE | ajoc_objects;

#ifdef OOA_HAVE_AC4_ASF
using namespace ooa;

// TS 103 190-2 tables 104 and A.29. In stereo all seven codes
// retain L/R. The OOA 9.1.6 extension uses system H's wide pair.
bool eligible(uint32_t layout, SpeakerRole role, const ooa_ac4_zone& zone) {
    using enum SpeakerRole;
    if (role == lfe) return false;
    if (layout == OOA_STEREO) return true;
    const bool front_top = role == top_front_left || role == top_front_right;
    const bool height = front_top || role == top_side_left || role == top_side_right ||
                        role == top_rear_left || role == top_rear_right;
    if (height && !zone.elevation) return false;
    const bool back = role == surround_left || role == surround_right || role == rear_left || role == rear_right;
    const bool side = role == side_left || role == side_right;
    const bool screen = role == centre || role == front_left || role == front_right;
    switch (zone.zone_mask) {
    case OOA_ZONE_EXCLUDE_BACK: return !back;
    case OOA_ZONE_EXCLUDE_SIDE: return !side;
    case OOA_ZONE_CENTRE_AND_BACK: return back || role == centre;
    case OOA_ZONE_SCREEN_ONLY: return screen;
    case OOA_ZONE_SURROUND_ONLY: return side || back;
    case OOA_AC4_ZONE_PROSCENIUM_ONLY:
        return screen || role == wide_left || role == wide_right ||
               (front_top && (layout == OOA_7_1_4 || layout == OOA_9_1_6));
    default: return true;
    }
}

ooa_status fail(ooa_ac4_reader& r, ooa_status status, uint32_t stage, const char* message,
                const ooa_ac4_block* source = nullptr) {
    auto& d = r.diagnostic;
    d.status = status;
    d.stage = stage;
    d.message = message;
    d.epoch = r.config.epoch;
    d.byte_known = d.au_known = 1;
    d.source_byte_offset = source ? source->source_byte_offset : r.offset;
    d.access_unit = source ? source->access_unit : r.units;
    return status;
}

// Probe in place for complete AUs. Copy just the unfinished sync frame,
// stopping at its declared end even when the chunk contains a second AU.
Ac4Inspection inspect(ooa_ac4_reader& r, std::span<const uint8_t> bytes, uint32_t& used) {
    if (r.config.input_mode == OOA_ACCESS_UNIT) {
        used = static_cast<uint32_t>(bytes.size());
        return inspect_ac4_sample(bytes);
    }
    if (r.partial.empty()) {
        auto info = inspect_ac4_frame(bytes);
        used = static_cast<uint32_t>(info.status == Ac4Status::need_input ? bytes.size() : info.consumed_bytes);
        if (info.status == Ac4Status::need_input) r.partial.assign(bytes.begin(), bytes.end());
        return info;
    }
    for (;;) {
        auto info = inspect_ac4_frame(r.partial);
        if (info.status != Ac4Status::need_input || bytes.empty()) return info;
        const auto take = std::min(info.required_bytes - r.partial.size(), bytes.size());
        r.partial.insert(r.partial.end(), bytes.begin(), bytes.begin() + take);
        bytes = bytes.subspan(take);
        used += static_cast<uint32_t>(take);
    }
}

ooa_status deliver(ooa_ac4_reader& r, ooa_ac4_block block,
                   std::span<const ac4::ObjectUpdate> updates, ooa_ac4_block* out) {
    block.frames = static_cast<uint32_t>(r.samples.size() / block.channels);
    if (r.position > INT64_MAX - block.frames)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "AC-4 sample clock overflow", &block);
    block.start_sample = r.position;
    block.pcm = r.samples.data();
    r.updates.clear();
    r.updates.reserve(updates.size());
    for (const auto& u : updates)
        r.updates.push_back({u.signal_index, u.sample_offset, u.ramp_samples, u.active,
                             u.gain, u.priority, u.x, u.y, u.z});
    block.object_update_count = static_cast<uint32_t>(r.updates.size());
    block.object_updates = r.updates.empty() ? nullptr : r.updates.data();
    if (r.config.required_flags & OOA_AC4_BIND_ZONES) {
        r.zones.clear();
        r.zones.reserve(updates.size());
        for (const auto& u : updates)
            r.zones.push_back({u.zone_mask, u.elevation, u.snap});
        block.object_zones = r.zones.empty() ? nullptr : r.zones.data();
    }
    if (r.config.required_flags & OOA_AC4_BIND_DIVERGENCE) {
        r.divergence.clear();
        r.divergence.reserve(updates.size());
        for (const auto& u : updates) r.divergence.push_back(u.divergence);
        block.object_divergence = r.divergence.empty() ? nullptr : r.divergence.data();
    }
    r.position += block.frames;
    return output(out, block);
}

ac4::AsfDecoder::Result decode_au(ooa_ac4_reader& r, const ac4::AsfDecoder::Input& input) {
    const auto flags = r.config.required_flags;
    if (flags & OOA_AC4_AJOC_CORE) return r.decoder.decode_ajoc_core(input);
#ifdef OOA_HAVE_AC4_AJOC
    if (flags & OOA_AC4_AJOC_ADAPTIVE_CORE)
        return r.decoder.decode_ajoc_adaptive_core(input, (flags & OOA_AC4_AJOC_QIN_ORDER) != 0);
    if (flags & ajoc_full) {
        // Readers predating the rates option expect a single final block.
        if (input.info.frame.frame_rate_index != 13 && !(flags & OOA_AC4_AJOC_RATES))
            return {"unsupported AC-4 A-JOC frame rate without opt-in"};
        const bool adaptive = (flags & OOA_AC4_AJOC_ADAPTIVE) != 0;
        return r.decoder.decode_ajoc_objects(input, adaptive || (flags & OOA_AC4_AJOC_WET), adaptive);
    }
#endif
    if (flags & OOA_AC4_DIRECT_OBJECTS)
        return r.decoder.decode_objects(input, (flags & OOA_AC4_BIND_OAMD) != 0,
                                        (flags & OOA_AC4_DIRECT_QMF) != 0);
    return r.decoder.decode(input, (flags & channel_flags) != 0, (flags & OOA_AC4_ASF_SEVEN_CHANNELS) != 0);
}

ooa_status deliver_pending(ooa_ac4_reader& r, ooa_ac4_block* out) {
    const auto& first = r.pending.front();
    const auto status = deliver(r, first.block, first.updates, out);
    r.pending.erase(r.pending.begin());
    return status;
}

ooa_status next(ooa_ac4_reader& r, std::span<const uint8_t> bytes, uint32_t& used, ooa_ac4_block* out) {
    if (r.config.input_mode == OOA_ACCESS_UNIT && bytes.size() > 0xffffff)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "AC-4 sample exceeds 24-bit frame length");
    const auto info = inspect(r, bytes, used);
    if (info.status == Ac4Status::need_input) return OOA_NEED_INPUT;
    if (info.status == Ac4Status::error) {
        const auto status = info.error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT;
        return fail(r, status, OOA_STAGE_FRAMING, info.error.data());
    }
    if (info.consumed_bytes > UINT64_MAX - r.offset)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "AC-4 byte clock overflow");
    const auto au = r.partial.empty() ? bytes.first(info.consumed_bytes) : std::span<const uint8_t>(r.partial);
    const auto flags = r.config.required_flags;
    const auto selector = [&](unsigned flag) -> std::optional<unsigned> {
        if (flags & flag) return r.config.presentation;
        return {};
    };
    const auto selected = ac4::select_presentation(info, selector(OOA_AC4_PRESENTATION_INDEX),
                                                   selector(OOA_AC4_PRESENTATION_ID));
    if (!selected.error.empty())
        return fail(r, OOA_UNSUPPORTED, OOA_STAGE_BASE, selected.error.data());
    const ac4::AsfDecoder::Input input{info, au, selected.index, (flags & selector_flags) != 0};
    auto& block = r.source;
    if (!r.decoder.assembling()) {
        block = {};
        block.epoch = r.config.epoch;
        block.access_unit = r.units;
        block.source_byte_offset = r.offset;
        block.sample_rate = info.frame.sample_rate;
        block.frame_rate_index = info.frame.frame_rate_index;
        block.sequence_counter = info.frame.sequence_counter;
        block.independent = info.frame.iframe_global;
        block.presentation_index = selected.index;
        block.presentation_count = info.frame.presentations;
        block.presentation_id = input.program().id.value_or(0);
        block.presentation_id_present = input.program().id.has_value();
    }
    auto result = decode_au(r, input);
    if (!result.error.empty()) {
        const auto status = result.error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT;
        return fail(r, status, result.oamd_error ? OOA_STAGE_OAMD : OOA_STAGE_BASE, result.error.data(), &block);
    }

    ++r.units;
    r.offset += info.consumed_bytes;
    r.partial.clear();
    block.source_bytes += static_cast<uint32_t>(info.consumed_bytes);
    if (r.decoder.assembling()) return OOA_NEED_INPUT;
    block.rate_fraction = r.decoder.rate_fraction();
    block.audio_frame_rate_index = r.decoder.frame_rate_index();
    block.channels = r.decoder.channels();
    block.channel_mode = r.decoder.channel_mode();
    block.lookahead_access_units = (1 + r.decoder.lookahead()) * block.rate_fraction - 1;
    block.input_dialnorm_dbfs = result.input.dialnorm_dbfs;
    block.drc_present = result.input.drc;
    block.dialogue_present = result.input.dialogue;
    block.emdf_payloads = result.input.emdf_payloads;
    r.samples = std::move(result.pcm);
    if (!block.lookahead_access_units) return deliver(r, block, result.updates, out);
    // The source clock advances on input. Metadata follows the oldest
    // audible block, including during a splice or a multi-block drain.
    r.pending.push_back({block, std::move(result.updates)});
    return r.samples.empty() ? OOA_NEED_INPUT : deliver_pending(r, out);
}
#endif

ooa_status advance(ooa_ac4_reader* reader, std::span<const uint8_t> bytes,
                   uint32_t* consumed, ooa_ac4_block* out) noexcept {
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    const auto flags = reader->config.required_flags;
    auto minimum = OOA_END_FIELD(ooa_ac4_block, pcm);
    if (flags & selector_flags)
        minimum = OOA_END_FIELD(ooa_ac4_block, presentation_id_present);
    else if (flags & OOA_AC4_HFR)
        minimum = OOA_END_FIELD(ooa_ac4_block, audio_frame_rate_index);
    else if (flags & OOA_AC4_BIND_DIVERGENCE)
        minimum = OOA_END_FIELD(ooa_ac4_block, object_divergence);
    else if (flags & OOA_AC4_BIND_ZONES)
        minimum = OOA_END_FIELD(ooa_ac4_block, object_zones);
    else if (flags & (OOA_AC4_BIND_OAMD | ajoc_objects))
        minimum = OOA_END_FIELD(ooa_ac4_block, object_updates);
    else if (flags & (OOA_AC4_ASF_SEVEN_CHANNELS | OOA_AC4_DIRECT_OBJECTS | OOA_AC4_AJOC_CORE))
        minimum = OOA_END_FIELD(ooa_ac4_block, channel_mode);
    if (out->struct_size < minimum) return OOA_ABI_MISMATCH;
#ifdef OOA_HAVE_AC4_ASF
    auto& r = *reader;
    if (r.diagnostic.status != OOA_OK) return r.diagnostic.status;
    if (r.ended && consumed) return OOA_INVALID_STATE;
    uint32_t used = 0;
    const auto status = guarded([&]() -> ooa_status {
        try {
            if (consumed) return next(r, bytes, used, out);
            if (!r.partial.empty()) return fail(r, OOA_TRUNCATED, OOA_STAGE_FRAMING, "truncated AC-4 sync frame");
            if (r.decoder.assembling())
                return fail(r, OOA_TRUNCATED, OOA_STAGE_FRAMING, "truncated AC-4 audio fragment sequence", &r.source);
            r.ended = true;
            if (r.pending.empty()) return OOA_END;
            r.samples = r.decoder.finish();
            return deliver_pending(r, out);
        } catch (const ac4::PcmOverflow& error) {
            return fail(r, OOA_CORRUPT, OOA_STAGE_BASE, error.message,
                        error.origin == ac4::PcmOverflow::filter ? &r.pending[error.preceding].block : &r.source);
        }
    });
    if (status < OOA_OK && r.diagnostic.status == OOA_OK)
        return fail(r, status, OOA_STAGE_HOST_DELIVERY, "AC-4 worker failure");
    if (consumed && status >= OOA_OK) *consumed = used;
    return status;
#else
    (void)bytes;
    (void)consumed;
    return OOA_UNSUPPORTED;
#endif
}
} // namespace

ooa_status OOA_CALL ac4_divergence_gains(uint32_t layout, const ooa_ac4_object_update* p,
                                         const ooa_ac4_zone* zone, double divergence,
                                         double* gains, uint32_t channels) noexcept {
    if (!p || !zone || !gains || layout == OOA_LAYOUT_CUSTOM || p->active > 1 ||
        zone->zone_mask > OOA_AC4_ZONE_PROSCENIUM_ONLY || zone->elevation > 1 || zone->snap > 1 ||
        !(p->x >= 0 && p->x <= 1 && p->y >= 0 && p->y <= 1 && p->z >= -1 && p->z <= 1) ||
        !std::isfinite(p->gain) || p->gain < 0 || !(divergence >= 0 && divergence <= 1))
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
    return guarded([&]() -> ooa_status {
        ooa_render_config config{};
        config.layout = layout;
        SpeakerLayout target;
        if (const auto s = render_target(config, target); s != OOA_OK) return s;
        if (target.size() != channels) return OOA_INVALID_ARGUMENT;
        // Build the interpolation grid from eligible speakers. Masking
        // after panning would lose a source sitting on a disabled speaker.
        detail::AllocentricPanner panner;
        const AdmCartesianState point{2 * p->x - 1, 1 - 2 * p->y, p->z};
        const bool system_j = layout == OOA_7_1_4 || layout == OOA_9_1_6;
        double nearest = std::numeric_limits<double>::infinity();
        std::size_t selected = 0;
        for (std::size_t i = 0; i < target.size(); ++i) {
            const auto role = target[i].role;
            if (!eligible(layout, role, *zone)) continue;
            const auto position = panner.add(i, detail::speaker_label(role, system_j));
            if (zone->snap) {
                // OOA snap uses the closest actual output in the same
                // Cartesian grid. Equal distances follow bus order.
                const double dx = position.x - point.x, dy = position.y - point.y, dz = position.z - point.z;
                const double d = dx * dx + dy * dy + dz * dz;
                // Each axis spans at most two units. Allow for rounding
                // the grid coordinates and summing three squared distances.
                constexpr double tie = 32 * std::numeric_limits<double>::epsilon();
                if (d + tie < nearest) {
                    nearest = d;
                    selected = i;
                }
            }
        }
        const auto output = std::span(gains, channels);
        if (!p->active || zone->snap) {
            std::ranges::fill(output, 0.0);
            if (p->active) output[selected] = p->gain;
            return OOA_OK;
        }
        // TS 103 448 §5.2.4, pseudocode 15. In the [-1,1] cube the
        // half-separation equals the signalled divergence, capped by
        // the nearer wall. Both points share the same filtered grid.
        const double dx = std::min(divergence, 1 - std::abs(point.x));
        if (dx > 0) {
            std::array<double, 16> right; // Up to 9.1.6.
            if (channels > right.size()) return OOA_UNSUPPORTED;
            panner.gains({point.x - dx, point.y, point.z}, output);
            panner.gains({point.x + dx, point.y, point.z}, std::span(right).first(channels));
            double power = 0;
            for (std::size_t i = 0; i < output.size(); ++i) {
                output[i] += right[i];
                power += output[i] * output[i];
            }
            const double norm = std::sqrt(power);
            for (auto& g : output) g = (g / norm) * p->gain;
        } else {
            panner.gains(point, output);
            for (auto& g : output) g *= p->gain;
        }
        return OOA_OK;
    });
#else
    (void)channels;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL ac4_point_gains(uint32_t layout, const ooa_ac4_object_update* p,
                                     const ooa_ac4_zone* zone, double* gains, uint32_t channels) noexcept {
    return ac4_divergence_gains(layout, p, zone, 0, gains, channels);
}

ooa_status OOA_CALL ac4_create(const ooa_ac4_config* config, ooa_ac4_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_ac4_config c{};
    if (const auto s = input(config, c, OOA_END_FIELD(ooa_ac4_config, input_mode)); s != OOA_OK) return s;
    const auto selection = c.required_flags & selector_flags;
    if (selection == selector_flags) return OOA_INVALID_ARGUMENT;
    if (selection && c.struct_size < OOA_END_FIELD(ooa_ac4_config, presentation)) return OOA_ABI_MISMATCH;
    const auto flags = c.required_flags & ~selector_flags;
    if (flags & ~(channel_flags | OOA_AC4_DIRECT_OBJECTS | direct_options | ajoc_flags | ajoc_options | spatial_options | OOA_AC4_HFR))
        return OOA_UNSUPPORTED;
    if ((flags & OOA_AC4_HFR) && !(flags & (OOA_AC4_DIRECT_OBJECTS | ajoc_flags))) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_AJOC_RATES) && !(flags & ajoc_full)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_AJOC_QIN_ORDER) && !(flags & OOA_AC4_AJOC_ADAPTIVE_CORE)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_BIND_DIVERGENCE) && !(flags & OOA_AC4_BIND_ZONES)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_BIND_ZONES) && !(flags & (OOA_AC4_BIND_OAMD | ajoc_objects)))
        return OOA_INVALID_ARGUMENT;
    if ((flags & ajoc_flags) && !std::has_single_bit(flags & ~(ajoc_options | spatial_options | OOA_AC4_HFR)))
        return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_DIRECT_OBJECTS) && (flags & channel_flags)) return OOA_INVALID_ARGUMENT;
    if ((flags & direct_options) && !(flags & OOA_AC4_DIRECT_OBJECTS)) return OOA_INVALID_ARGUMENT;
    if (c.input_mode > OOA_BYTE_STREAM) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
#ifndef OOA_HAVE_AC4_AJOC
    if (flags & (ajoc_objects | OOA_AC4_DIRECT_QMF)) return OOA_UNSUPPORTED;
#endif
    return guarded([&]() -> ooa_status {
        auto reader = std::make_unique<ooa_ac4_reader>();
        reader->configure(c);
        *out = reader.release();
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL ac4_destroy(ooa_ac4_reader* reader) noexcept { delete reader; }

ooa_status OOA_CALL ac4_push(ooa_ac4_reader* reader, const uint8_t* bytes, uint32_t count,
                             uint32_t* consumed, ooa_ac4_block* out) noexcept {
    if (!consumed) return OOA_INVALID_ARGUMENT;
    *consumed = 0;
    if (count && !bytes) return OOA_INVALID_ARGUMENT;
    if (reader && reader->config.input_mode == OOA_ACCESS_UNIT && !count) return OOA_INVALID_ARGUMENT;
    return advance(reader, {bytes, count}, consumed, out);
}

ooa_status OOA_CALL ac4_finish(ooa_ac4_reader* reader, ooa_ac4_block* out) noexcept {
    return advance(reader, {}, nullptr, out);
}

ooa_status OOA_CALL ac4_reset(ooa_ac4_reader* reader, uint64_t epoch) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    const auto config = reader->config;
    *reader = {};
    reader->configure(config);
    reader->config.epoch = epoch;
    return OOA_OK;
}

ooa_status OOA_CALL ac4_diagnostic(const ooa_ac4_reader* reader, ooa_diagnostic* out) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    return output(out, reader->diagnostic);
}
} // namespace host
