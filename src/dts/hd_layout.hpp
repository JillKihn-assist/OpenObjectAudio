// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_access_unit.hpp>

#include <optional>

namespace ooa::dts {

// The ExSS directory has already verified the component sync and extent.
std::string_view read_embedded_core(std::span<const std::uint8_t> component, DtsFrame& frame) noexcept;

// TS 102 114 F.4.2.3. Convert a parsed ExSS interval to the asset's
// sample clock, including intervals with only a partial contribution.
inline std::optional<unsigned> exss_samples(unsigned duration, unsigned clock, unsigned rate) noexcept {
    const auto ticks = std::uint64_t{duration} * rate;
    if (!clock || ticks % clock) return {};
    return static_cast<unsigned>(ticks / clock);
}

struct HdLayout {
    unsigned clock{}, duration{}, channels{}, groups{}, rate{}, bits{};

    std::string_view configure(const DtsHdFrame& frame, const DtsHdAsset& asset) noexcept;

    bool matches(const DtsAccessUnitResult& unit, unsigned frames, unsigned sample_rate) const noexcept {
        return (!unit.has_core() || std::uint64_t{frames} * unit.core.sample_rate ==
                                    std::uint64_t{sample_rate} * unit.core.samples) &&
               (!clock || std::uint64_t{frames} * clock == std::uint64_t{sample_rate} * duration);
    }
};

std::string_view configure_hd(const DtsAccessUnitResult& unit, HdLayout& hd) noexcept;

// Resolve the ExSS 0 presentation to a borrowed, independent LBR asset.
// The decoder and container clock must follow the same logical ID.
std::string_view select_lbr_asset(const DtsHdFrame& hd, std::optional<unsigned> presentation,
                                  const DtsHdAsset*& selected) noexcept;

// Table 7-15. The low four bits belong to the separate Core substream.
// An independent XLL asset can also be selected without that substream.
inline bool matches_components(const DtsAccessUnitResult& unit, unsigned components) noexcept {
    const unsigned mask = unit.hd.assets[0].component_mask;
    if (unit.core.in_exss) {
        // Table E-2 constructions 20 and 21 each have one extension.
        using enum DtsHdComponentKind;
        return (components == static_cast<unsigned>(xxch) || components == static_cast<unsigned>(xll)) &&
               mask == (components | static_cast<unsigned>(core));
    }
    if (components == static_cast<unsigned>(DtsHdComponentKind::xll) && mask == components)
        return !unit.hd.assets[0].xll.has_core_residual;
    unsigned base = 0x001;
    if (unit.core.extension_present) {
        switch (unit.core.extension_id) {
        case 0: base |= 0x008; break; // XCh
        case 2: base |= 0x004; break; // X96
        case 6:
            // Table E-2, constructions 8 and 12. An embedded XXCH can
            // accompany external XBR or X96, but is not an XLL reference.
            if (components != static_cast<unsigned>(DtsHdComponentKind::xbr) &&
                components != static_cast<unsigned>(DtsHdComponentKind::x96)) return false;
            base |= 0x002;
            break;
        default: return false;
        }
    }
    return mask == (components | base);
}

} // namespace ooa::dts
