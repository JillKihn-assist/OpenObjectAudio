// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>

namespace ooa::wasapi {

// Writes one JSON array to stdout. An unsupported format is a completed query.
[[nodiscard]] int report_endpoints(std::span<const std::uint8_t, 52> descriptor);

} // namespace ooa::wasapi
