// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd.hpp>

namespace ooa::detail {
// Apply the coded references to an endpoint in slot order.
void resolve_oamd_references(OamdObjectState& state, const OamdObjectState* previous,
                             const OamdObjectState* neighbor);
} // namespace ooa::detail
