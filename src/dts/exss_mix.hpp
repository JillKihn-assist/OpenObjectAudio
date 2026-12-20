// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

struct MixDrcReport {
    unsigned requested_percent{}, asset_mask{}, rev2_mask{}, custom_mask{};
};

struct MixXllReport {
    unsigned asset_mask{}, core_mask{}, muted_mask{}, fade_in_mask{};
};

// One worker per presentation. Each active asset has its own prediction,
// synthesis and coefficient history, keyed by ID rather than wire order.
//
// With resample set, a supplementary voice can run at twice or half the
// primary rate within the 44.1/88.2 or 48/96 kHz family. Output then
// waits for the next complete Core group
// (one AU for unsplit audio). finish() drains the last complete group.
class ExssMixDecoder {
public:
    explicit ExssMixDecoder(unsigned presentation, unsigned drc_percent = 100, bool resample = false);
    ExssMixDecoder(const ExssMixDecoder&);
    ~ExssMixDecoder();
    void reset() noexcept;
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> au, bool preroll = false);
    [[nodiscard]] DtsPcmResult finish();
    // A held group can consist entirely of preroll. Its counts include
    // only audible intervals, on the source byte and primary sample clocks.
    bool holding() const noexcept;
    unsigned held_aus() const noexcept;
    unsigned held_bytes() const noexcept;
    unsigned held_samples() const noexcept;
    bool resampling() const noexcept;
    unsigned lookahead_samples() const noexcept; // FIR support on the primary clock.
    const ExssSelection& selection() const noexcept { return selection_; }
    unsigned asset_mask() const noexcept;
    unsigned pending_core_aus(bool include_preroll = true) const noexcept;
    unsigned exss_core_aus() const noexcept;
    unsigned grouped_fallback_aus() const noexcept;
    const MixDrcReport& drc_report() const noexcept { return report_; }
    const MixXllReport& xll_report() const noexcept { return xll_; }
    bool missing_xll() const noexcept;
    bool muted() const noexcept { return all_muted_; }
    bool fade_in() const noexcept { return all_faded_; }

private:
    struct State;
    struct Group;
    ExssSelection selection_;
    MixDrcReport report_;
    MixXllReport xll_;
    bool all_muted_{}, all_faded_{}, resample_{};
    std::unique_ptr<State> state_;
    void clear_reports() noexcept;
    DtsPcmResult deliver(Group& ready);
};

} // namespace ooa::dts
