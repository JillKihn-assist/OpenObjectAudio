// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../audio_math.hpp"

namespace ooa::eac3 {

// The rising half of the symmetric 512-point window in TS 102 366 Table 6.33.
[[nodiscard]] inline const std::array<double, 256>& kbd_window() noexcept {
    return kbd_rise<256, 5>();
}

} // namespace ooa::eac3
