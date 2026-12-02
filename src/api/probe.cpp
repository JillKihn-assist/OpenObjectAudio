// SPDX-License-Identifier: Apache-2.0
// The access unit at the start of a byte stream and its programmes (ABI 1.2):
// syncframes read contiguously from the first byte, grouped as the byte-stream
// decoder groups them (the unit ends where a syncframe of independent
// substream 0 follows six blocks of it), then checked by
// inspect_eac3_access_unit() as one ISO BMFF sample is.
#include "internal.hpp"
#include <ooa/eac3_access_unit.hpp>

namespace host {
namespace {
ooa_status framing_status(ooa::Eac3Error error) {
    using ooa::Eac3Error;
    if (error == Eac3Error::truncated_header || error == Eac3Error::truncated_frame) return OOA_TRUNCATED;
    if (error == Eac3Error::unsupported_bitstream_id) return OOA_UNSUPPORTED;
    return OOA_CORRUPT;
}
uint32_t programme_type(ooa::Eac3StreamType type) {
    return type == ooa::Eac3StreamType::ac3_core             ? OOA_PROGRAMME_AC3_CORE
           : type == ooa::Eac3StreamType::converted_from_ac3 ? OOA_PROGRAMME_CONVERTED_FROM_AC3
                                                             : OOA_PROGRAMME_INDEPENDENT;
}
} // namespace

ooa_status OOA_CALL access_unit_probe(const ooa_probe_input* in, ooa_access_unit_info* out) noexcept {
    return guarded([&]() -> ooa_status {
        ooa_probe_input p{};
        auto s = input(in, p, OOA_END_FIELD(ooa_probe_input, at_end));
        if (s != OOA_OK)
            return s;
        if (p.required_flags)
            return OOA_UNSUPPORTED;
        if (p.at_end > 1 || (p.byte_count && !p.bytes) || p.byte_count > std::numeric_limits<std::size_t>::max())
            return OOA_INVALID_ARGUMENT;
        ooa_access_unit_info info{};
        auto report = [&](ooa_status status, uint64_t offset) {
            info.error_byte_offset = offset;
            const auto written = output(out, info);
            return written != OOA_OK ? written : status;
        };
        const std::span<const uint8_t> bytes(p.bytes, static_cast<std::size_t>(p.byte_count));
        ooa::Eac3SyncframeReader reader(bytes);
        unsigned blocks = 0;
        std::size_t end = 0;
        for (;;) {
            const auto r = reader.next();
            if (r.error == ooa::Eac3Error::end_of_input) {
                if (!p.at_end)
                    return report(OOA_NEED_INPUT, bytes.size());
                if (blocks != 6)
                    return report(OOA_TRUNCATED, bytes.size());
                end = bytes.size();
                break;
            }
            if (r.error == ooa::Eac3Error::truncated_frame && blocks == 6) {
                // The next unit's first syncframe is incomplete; its header decides.
                const auto next = ooa::parse_eac3_syncframe_header(bytes.subspan(r.byte_offset));
                if (next.error == ooa::Eac3Error::none && next.header.stream_type != ooa::Eac3StreamType::dependent &&
                    next.header.substream_id == 0) {
                    end = r.byte_offset;
                    break;
                }
            }
            if (r.error != ooa::Eac3Error::none) {
                const auto status = framing_status(r.error);
                return report(status == OOA_TRUNCATED && !p.at_end ? OOA_NEED_INPUT : status, r.byte_offset);
            }
            const auto& h = r.frame.header;
            const bool primary = h.stream_type != ooa::Eac3StreamType::dependent && h.substream_id == 0;
            if (primary && blocks == 6) {
                end = r.byte_offset;
                break;
            }
            if (!primary && r.byte_offset == 0)
                return report(OOA_CORRUPT, 0);
            if (primary && (blocks += h.audio_blocks) > 6)
                return report(OOA_CORRUPT, r.byte_offset);
            if (r.byte_offset + r.frame.bytes.size() > ooa::eac3_max_access_unit_bytes)
                return report(OOA_LIMIT_EXCEEDED, r.byte_offset);
        }
        const auto unit = ooa::inspect_eac3_access_unit(bytes.first(end));
        if (unit.error != ooa::Eac3Error::none)
            return report(framing_status(unit.error), unit.byte_offset);
        const auto& u = unit.info;
        info.byte_count = end;
        info.sample_rate = u.sample_rate_hz;
        info.sample_count = u.samples_per_substream;
        info.syncframe_count = static_cast<uint32_t>(u.syncframe_count);
        info.time_groups = u.time_groups;
        info.programme_count = u.independent_substreams;
        info.dependent_substreams = u.dependent_substreams;
        for (unsigned i = 0; i < u.independent_substreams; ++i)
            info.programmes[i] = {programme_type(u.programmes[i].stream_type), u.programmes[i].dependent_substreams};
        return report(OOA_OK, 0);
    });
}
} // namespace host
