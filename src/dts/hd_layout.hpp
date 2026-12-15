// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_access_unit.hpp>

namespace ooa::dts {

struct HdLayout {
    unsigned clock{}, duration{}, channels{}, groups{}, rate{}, bits{};

    bool matches(const DtsAccessUnitResult& unit, unsigned frames, unsigned sample_rate) const noexcept {
        return (!unit.has_core() || std::uint64_t{frames} * unit.core.sample_rate ==
                                    std::uint64_t{sample_rate} * unit.core.samples) &&
               (!clock || std::uint64_t{frames} * clock == std::uint64_t{sample_rate} * duration);
    }
};

std::string_view configure_hd(const DtsAccessUnitResult& unit, HdLayout& hd) noexcept;

// Table 7-15. The low four bits belong to the separate Core substream.
// An independent XLL asset can also be selected without that substream.
inline bool matches_components(const DtsAccessUnitResult& unit, DtsHdComponentKind kind) noexcept {
    const unsigned mask = unit.hd.assets[0].component_mask;
    const unsigned component = static_cast<unsigned>(kind);
    if (kind == DtsHdComponentKind::xll && mask == component)
        return !unit.hd.assets[0].xll.has_core_residual;
    unsigned base = 0x001;
    if (unit.core.extension_present) {
        switch (unit.core.extension_id) {
        case 0: base |= 0x008; break; // XCh
        case 2: base |= 0x004; break; // X96
        default: return false;
        }
    }
    return mask == (component | base);
}

} // namespace ooa::dts
