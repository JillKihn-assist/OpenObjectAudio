// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_frame.hpp"
#include <ooa/dts_decoder.hpp>
#include <optional>

namespace ooa::dts {

// One LBR programme, including unapplied tonal envelopes and filter history.
class LbrDecoder {
public:
    explicit LbrDecoder(std::optional<unsigned> presentation = {}, lbr::Mix mix = lbr::Mix::original);
    LbrDecoder(const LbrDecoder&);
    ~LbrDecoder();
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    void reset() noexcept;

private:
    struct State;
    std::optional<unsigned> presentation_;
    lbr::Mix mix_;
    std::unique_ptr<State> state_;
    bool failed_{};
};

} // namespace ooa::dts
