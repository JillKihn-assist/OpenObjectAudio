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

} // namespace ooa::dts
