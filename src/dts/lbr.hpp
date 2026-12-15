// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

// One LBR programme, including unapplied tonal envelopes and filter history.
class LbrDecoder {
public:
    LbrDecoder();
    LbrDecoder(const LbrDecoder&);
    ~LbrDecoder();
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
    bool failed_{};
};

} // namespace ooa::dts
