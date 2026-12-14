// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd.hpp>

#include <string_view>

namespace ooa::detail {
struct TruehdObjects {
    const OamdObjects* objects;
    std::string_view error;
};

// A single default owner makes the timeline and its extension references unambiguous.
inline TruehdObjects truehd_objects(const OamdFrame& frame) noexcept {
    const OamdObjects* objects = nullptr;
    for (const auto& element : frame.elements) {
        if (element.id != 1) continue;
        if (objects || element.alternate_id) return {nullptr, "ambiguous_oamd_objects"};
        objects = std::get_if<OamdObjects>(&element.data);
    }
    if (!objects) return {nullptr, "missing_oamd_objects"};
    return {objects, {}};
}
} // namespace ooa::detail
