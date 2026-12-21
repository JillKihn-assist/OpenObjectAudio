// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <optional>
#include <string_view>

namespace ooa::ac4 {

struct PresentationSelection {
    unsigned index{}; // Zero-based index in this frame's TOC.
    std::string_view error{};
};

// At most one explicit selector. Resolve the ID again on every frame
// because TOC order can change while a presentation keeps its ID.
[[nodiscard]] inline PresentationSelection select_presentation(const Ac4Inspection& info,
                                                              std::optional<unsigned> index,
                                                              std::optional<unsigned> id) noexcept {
    if (index) {
        if (*index >= info.programs.size()) return {.error = "unsupported AC-4 presentation index outside TOC"};
    } else if (id) {
        for (unsigned i = 0; i < info.programs.size(); ++i) {
            if (info.programs[i].id != id) continue;
            if (index) return {.error = "unsupported ambiguous AC-4 presentation ID in TOC"};
            index = i;
            // Part 1 membership IDs may repeat. The bitstream v2 TOC
            // parser already enforces Part 2 §6.3.2.2.4a uniqueness.
            if (info.frame.bitstream_version == 2) break;
        }
        if (!index) return {.error = "unsupported missing AC-4 presentation ID in TOC"};
    } else {
        if (info.programs.size() != 1)
            return {.error = "unsupported AC-4 presentation layout (requires one presentation or a selector)"};
        index = 0;
    }
    if (!info.programs[*index].enabled) return {.error = "unsupported disabled AC-4 TOC presentation"};
    return {*index};
}

} // namespace ooa::ac4
