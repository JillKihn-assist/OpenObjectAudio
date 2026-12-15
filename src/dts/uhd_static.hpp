// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/dts_uhd_objects.hpp>

namespace ooa::dts {

// General-mix L&D block. The packet assembler supplies a fresh entry and
// owns the packet counters and completion state. A first packet suffices
// for the declared count and the presentation's first measurement.
void read_static_parameters(std::span<const std::uint8_t> bytes, DtsUhdStaticMetadata& out, bool first_only);

// A full channel-based mix carries one nominal measurement inline.
// Consume through the final profile and preserve the following object bits.
[[nodiscard]] DtsUhdStaticMetadata read_full_mix_parameters(BitReader& bits);

} // namespace ooa::dts
