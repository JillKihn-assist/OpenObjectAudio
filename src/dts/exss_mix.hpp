// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

// One worker per presentation. Each active asset has its own prediction,
// synthesis and coefficient history, keyed by ID rather than wire order.
class ExssMixDecoder {
public:
    explicit ExssMixDecoder(unsigned presentation);
    ExssMixDecoder(const ExssMixDecoder&);
    ~ExssMixDecoder();
    void reset() noexcept;
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> au, bool preroll = false);
    const ExssSelection& selection() const noexcept { return selection_; }
    unsigned asset_mask() const noexcept;

private:
    struct State;
    ExssSelection selection_;
    std::unique_ptr<State> state_;
};

} // namespace ooa::dts
