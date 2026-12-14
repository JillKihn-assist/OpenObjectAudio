// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/iec61937.hpp>

namespace ooa {

// Offline DTS type IV, single burst, 8 x 192 kHz carrier. Supply one normal
// 48 kHz BE16 core (512 or 1024 samples), its zero padding to a 32-bit
// boundary and one ExSS 0 with a recognized audio component. The entire AU
// must fit. Framing and ExSS navigation are checked, audio stays encoded.
[[nodiscard]] Iec61937Result pack_iec61937_dts_hd(std::span<const std::uint8_t> access_unit);

} // namespace ooa
