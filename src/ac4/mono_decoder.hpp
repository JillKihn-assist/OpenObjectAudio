// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "synthesis.hpp"
#include <ooa/ac4_probe.hpp>

namespace ooa::ac4 {

// Part 1, fixed long windows without rate conversion. A worker supplies
// each validated directory and its complete sync frame in coded order.
class MonoDecoder {
public:
    static constexpr unsigned samples = 2048;
    [[nodiscard]] std::string_view decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                          std::span<float, samples> output);
    [[nodiscard]] unsigned sample_rate() const noexcept { return rate_; }

private:
    Synthesis transform_{samples};
    unsigned rate_{}, sequence_{};
};

} // namespace ooa::ac4
