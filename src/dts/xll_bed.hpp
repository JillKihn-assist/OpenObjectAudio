// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include "xll_buffer.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

struct CorePlane {
    SpeakerRole role;
    std::vector<std::int32_t> samples; // Signed Q23 on the Core sample clock.
};

// Resolve the lossless frame on the current Core clock before selecting
// the reference filter bank or decoding any height or object extension.
class XllBedDecoder {
public:
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] std::string_view preroll(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] std::string_view select(DtsAccessUnitResult& unit, std::span<const std::uint8_t>& exss);
    [[nodiscard]] DtsPcmResult decode_selected(const DtsAccessUnitResult& unit,
        std::span<const std::uint8_t> exss, std::span<const CorePlane> core);
    const HdLayout& layout() const noexcept { return layout_; }
    bool waiting() const noexcept { return waiting_; }
    void reset() noexcept { *this = {}; }

private:
    DtsPcmResult consume(std::span<const std::uint8_t> access_unit, bool preroll);
    HdLayout layout_;
    bool waiting_{};
    XllBuffer buffer_;
};

} // namespace ooa::dts
