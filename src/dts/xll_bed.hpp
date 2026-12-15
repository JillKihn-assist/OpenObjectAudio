// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

struct CorePlane {
    SpeakerRole role;
    std::vector<std::int32_t> samples; // Signed Q23 on the Core sample clock.
};

// The complete XLL frame and the optional Core planes must belong to the
// same AU. Decode the compatibility mix before any height or object unfold.
class XllBedDecoder {
public:
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] DtsPcmResult decode(const DtsAccessUnitResult& unit, std::span<const std::uint8_t> exss,
                                      std::span<const CorePlane> core);
    const HdLayout& layout() const noexcept { return layout_; }
    void reset() noexcept { layout_ = {}; }

private:
    HdLayout layout_;
};

} // namespace ooa::dts
