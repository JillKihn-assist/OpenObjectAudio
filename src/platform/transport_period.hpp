// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../transport/inspect_bursts.hpp"

#include <ooa/transport.h>

namespace ooa::iec {

// Pc distinguishes AC-3 from E-AC-3 on their shared transport type.
// All other stream properties come from the producer's validated AU.
inline Inspection identify(const ooa_transport_period& first) {
    using enum Format;
    Inspection stream;
    switch (first.pc & 31) {
    case 1: stream.format = ac3; break;
    case 21: stream.format = eac3; break;
    case 11: case 12: case 13: stream.format = dts_core; break;
    case 17: stream.format = first.pc & 0x800 ? dts_uhd : dts_hd; break;
    case 22: stream.format = truehd_mat; break;
    default: return {};
    }
    stream.accept(first.carrier_rate_hz, first.carrier_channels, first.carrier_frames);
    stream.source_rate_hz = first.source_rate_hz;
    stream.source_channels = first.source_channels;
    return stream;
}

} // namespace ooa::iec
