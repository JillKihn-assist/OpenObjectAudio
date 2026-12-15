// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>

namespace ooa::dts::xll {

// One restored channel, with N samples per band and 2N output samples.
// History is in stream order (TS 102 114 §8.5.2.4) and seeds this AU only.
void synthesize(std::span<const std::int32_t> low, std::span<const std::int32_t> high,
                std::span<const std::int32_t, 7> history, std::span<std::int32_t> output);

} // namespace ooa::dts::xll
