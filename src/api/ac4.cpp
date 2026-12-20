// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_AC4_ASF
#include "../ac4/asf_decoder.hpp"
#include "../ac4/pcm.hpp"
#include <utility>
#endif

struct ooa_ac4_reader {
    ooa_ac4_config config{};
    ooa_diagnostic diagnostic{};
#ifdef OOA_HAVE_AC4_ASF
    ooa::ac4::AsfDecoder decoder;
    std::vector<uint8_t> partial;
    std::vector<float> samples;
    ooa_ac4_block pending{};
    uint64_t offset{}, units{};
    int64_t position{};
    bool ended{};
#endif
};

namespace host {
namespace {
#ifdef OOA_HAVE_AC4_ASF
using namespace ooa;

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

ooa_status deliver(ooa_ac4_reader& r, ooa_ac4_block block, ooa_ac4_block* out) {
    block.frames = static_cast<uint32_t>(r.samples.size() / block.channels);
    if (r.position > INT64_MAX - block.frames)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "AC-4 sample clock overflow", &block);
    block.start_sample = r.position;
    block.pcm = r.samples.data();
    r.position += block.frames;
    return output(out, block);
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
    const bool seven = (r.config.required_flags & OOA_AC4_ASF_SEVEN_CHANNELS) != 0;
    auto result = r.decoder.decode(info, au, seven || (r.config.required_flags & OOA_AC4_ASF_MULTICHANNEL), seven);
    if (!result.error.empty()) {
        const auto status = result.error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT;
        return fail(r, status, OOA_STAGE_BASE, result.error.data());
    }

    ooa_ac4_block block{};
    block.epoch = r.config.epoch;
    block.access_unit = r.units++;
    block.source_byte_offset = r.offset;
    block.source_bytes = static_cast<uint32_t>(info.consumed_bytes);
    block.sample_rate = info.frame.sample_rate;
    block.channels = r.decoder.channels();
    block.channel_mode = r.decoder.channel_mode();
    block.frame_rate_index = info.frame.frame_rate_index;
    block.sequence_counter = info.frame.sequence_counter;
    block.independent = info.frame.iframe_global;
    block.lookahead_access_units = info.frame.frame_rate_index != 13;
    block.input_dialnorm_dbfs = result.input.dialnorm_dbfs;
    block.drc_present = result.input.drc;
    block.dialogue_present = result.input.dialogue;
    block.emdf_payloads = result.input.emdf_payloads;
    r.offset += block.source_bytes;
    r.partial.clear();
    // The centred FIR and its metadata advance together. The final AU
    // stays pending until finish, with its own clock and source identity.
    if (block.lookahead_access_units) block = std::exchange(r.pending, block);
    if (result.pcm.empty()) return OOA_NEED_INPUT;
    r.samples = std::move(result.pcm);
    return deliver(r, block, out);
}
#endif

ooa_status advance(ooa_ac4_reader* reader, std::span<const uint8_t> bytes,
                   uint32_t* consumed, ooa_ac4_block* out) noexcept {
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    const auto minimum = (reader->config.required_flags & OOA_AC4_ASF_SEVEN_CHANNELS)
        ? OOA_END_FIELD(ooa_ac4_block, channel_mode) : OOA_END_FIELD(ooa_ac4_block, pcm);
    if (out->struct_size < minimum) return OOA_ABI_MISMATCH;
#ifdef OOA_HAVE_AC4_ASF
    auto& r = *reader;
    if (r.diagnostic.status != OOA_OK) return r.diagnostic.status;
    if (r.ended) return consumed ? OOA_INVALID_STATE : OOA_END;
    uint32_t used = 0;
    const auto status = guarded([&]() -> ooa_status {
        try {
            if (consumed) return next(r, bytes, used, out);
            if (!r.partial.empty()) return fail(r, OOA_TRUNCATED, OOA_STAGE_FRAMING, "truncated AC-4 sync frame");
            r.ended = true;
            r.samples = r.decoder.finish();
            return r.samples.empty() ? OOA_END : deliver(r, r.pending, out);
        } catch (const ac4::PcmOverflow& error) {
            return fail(r, OOA_CORRUPT, OOA_STAGE_BASE, error.message,
                        error.origin == ac4::PcmOverflow::filter ? &r.pending : nullptr);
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

ooa_status OOA_CALL ac4_create(const ooa_ac4_config* config, ooa_ac4_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_ac4_config c{};
    if (const auto s = input(config, c, OOA_END_FIELD(ooa_ac4_config, input_mode)); s != OOA_OK) return s;
    if (c.required_flags & ~(OOA_AC4_ASF_MULTICHANNEL | OOA_AC4_ASF_SEVEN_CHANNELS)) return OOA_UNSUPPORTED;
    if (c.input_mode > OOA_BYTE_STREAM) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
    return guarded([&]() -> ooa_status {
        auto reader = std::make_unique<ooa_ac4_reader>();
        reader->config = c;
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
    reader->config = config;
    reader->config.epoch = epoch;
    return OOA_OK;
}

ooa_status OOA_CALL ac4_diagnostic(const ooa_ac4_reader* reader, ooa_diagnostic* out) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    return output(out, reader->diagnostic);
}
} // namespace host
