// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

struct MixDrcReport {
    unsigned requested_percent{}, asset_mask{}, rev2_mask{}, custom_mask{};
};

// One worker per presentation. Each active asset has its own prediction,
// synthesis and coefficient history, keyed by ID rather than wire order.
class ExssMixDecoder {
public:
    explicit ExssMixDecoder(unsigned presentation, unsigned drc_percent = 100);
    ExssMixDecoder(const ExssMixDecoder&);
    ~ExssMixDecoder();
    void reset() noexcept;
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> au, bool preroll = false);
    const ExssSelection& selection() const noexcept { return selection_; }
    unsigned asset_mask() const noexcept;
    const MixDrcReport& drc_report() const noexcept { return report_; }

private:
    struct State;
    ExssSelection selection_;
    MixDrcReport report_;
    std::unique_ptr<State> state_;
};

} // namespace ooa::dts
