// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/core_span.hpp"
#include <ooa/iec61937.hpp>

namespace ooa::iec {

struct CompatibleCore {
    unsigned presentation;
    dts::CoreSpan span{};

    // A successful partial contribution leaves span.pending() true.
    [[nodiscard]] Iec61937Result push(std::span<const std::uint8_t> au);
};

} // namespace ooa::iec
