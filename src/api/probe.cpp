// SPDX-License-Identifier: Apache-2.0
// The access unit at the start of a byte stream and its programmes (ABI 1.2):
// syncframes read contiguously from the first byte, grouped as the byte-stream
// decoder groups them (the unit ends where a syncframe of independent
// substream 0 follows six blocks of it), then checked by
// inspect_eac3_access_unit() as one ISO BMFF sample is.
#include "internal.hpp"
#include "../eac3_access_unit_probe.hpp"

namespace host {
namespace {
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
        ooa::detail::Eac3AccessUnitProbe probe;
        const auto status = probe.scan(bytes, p.at_end);
        if (status != OOA_OK)
            return report(status, probe.offset);
        const auto unit = ooa::inspect_eac3_access_unit(bytes.first(probe.offset));
        if (unit.error != ooa::Eac3Error::none)
            return report(ooa::detail::framing_status(unit.error), unit.byte_offset);
        const auto& u = unit.info;
        info.byte_count = probe.offset;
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
