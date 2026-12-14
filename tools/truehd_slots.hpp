// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd.hpp>
#include <iostream>

inline void write_truehd_slot(const ooa::OamdSlot& slot) {
    if (const auto* bed = std::get_if<ooa::OamdBedSlot>(&slot)) {
        constexpr const char* names[]{"L", "R", "C", "LFE", "Ls", "Rs", "Lb", "Rb", "Tfl",
                                      "Tfr", "Tsl", "Tsr", "Tbl", "Tbr", "Lw", "Rw", "LFE2"};
        std::cout << names[static_cast<unsigned>(bed->speaker)];
    } else if (const auto* isf = std::get_if<ooa::OamdIsfSlot>(&slot)) {
        std::cout << "MULZ"[static_cast<unsigned>(isf->ring)] << isf->number;
    } else {
        std::cout << "Obj" << std::get<ooa::OamdDynamicSlot>(slot).ordinal + 1;
    }
}
