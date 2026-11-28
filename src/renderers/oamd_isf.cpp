// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace ooa::oamd_render {
namespace {
using Label = IsfOutputSpeaker;
using Role = SpeakerRole;

// The six qualified native layouts implement TS 103 448 Annex A. Its Tl/Tr
// pair occupies the top-side positions. A top-front pair has separate labels.
Label output_label(Role role) {
    switch (role) {
    case Role::front_left: return Label::left;
    case Role::front_right: return Label::right;
    case Role::centre: return Label::centre;
    case Role::side_left:
    case Role::surround_left: return Label::left_surround;
    case Role::side_right:
    case Role::surround_right: return Label::right_surround;
    case Role::rear_left: return Label::left_back;
    case Role::rear_right: return Label::right_back;
    case Role::top_side_left: return Label::top_left;
    case Role::top_side_right: return Label::top_right;
    case Role::top_front_left: return Label::top_front_left;
    case Role::top_front_right: return Label::top_front_right;
    case Role::top_rear_left: return Label::top_back_left;
    case Role::top_rear_right: return Label::top_back_right;
    default: throw std::logic_error("unqualified ISF target");
    }
}

std::optional<unsigned> row_index(OamdIsfSlot slot) {
    if (slot.format >= detail::isf_rings.size()) return {};
    const auto& counts = detail::isf_rings[slot.format];
    const auto ring = static_cast<unsigned>(slot.ring);
    if (ring >= counts.size() || slot.number == 0 || slot.number > counts[ring]) return {};
    return std::accumulate(counts.begin(), counts.begin() + ring, slot.number - 1);
}
} // namespace

OamdRenderError prepare_isf(Target& target, std::span<const OamdIsfMatrixView> tables) {
    using Error = OamdRenderError;
    if (tables.empty()) return Error::none;
    std::vector<std::pair<std::size_t, Label>> speakers;
    for (std::size_t i = 0; i < target.layout.size(); ++i)
        if (target.layout[i].role != Role::lfe) speakers.emplace_back(i, output_label(target.layout[i].role));

    for (const auto& table : tables) {
        if (table.outputs.size() != speakers.size()) continue;
        for (auto label : table.outputs)
            if (unsigned(label) > unsigned(Label::right_screen) || std::ranges::count(table.outputs, label) != 1)
                return Error::invalid_isf_matrix;
        std::vector<std::pair<std::size_t, std::size_t>> columns;
        for (auto [out, label] : speakers) {
            const auto column = std::ranges::find(table.outputs, label);
            if (column != table.outputs.end()) columns.emplace_back(out, column - table.outputs.begin());
        }
        if (columns.size() != speakers.size()) continue;

        if (table.inputs.empty()) return Error::invalid_isf_matrix;
        const auto format = table.inputs.front().format;
        if (format >= detail::isf_rings.size()) return Error::invalid_isf_matrix;
        const auto& counts = detail::isf_rings[format];
        const auto rows = std::accumulate(counts.begin(), counts.end(), 0u);
        if (table.inputs.size() != rows || table.coefficients.size() != rows * columns.size())
            return Error::invalid_isf_matrix;
        std::vector<std::size_t> source_rows(rows, rows);
        for (std::size_t src = 0; src < rows; ++src) {
            const auto& slot = table.inputs[src];
            const auto i = row_index(slot);
            if (slot.format != format || !i || source_rows[*i] != rows) return Error::invalid_isf_matrix;
            source_rows[*i] = src;
        }
        if (!std::ranges::all_of(table.coefficients, [](float x) { return std::isfinite(x); }))
            return Error::invalid_isf_matrix;

        auto& matrix = target.isf[format];
        if (!matrix.empty()) return Error::invalid_isf_matrix;
        matrix.assign(rows, std::vector<float>(target.layout.size()));
        for (std::size_t i = 0; i < rows; ++i)
            for (auto [out, col] : columns)
                matrix[i][out] = table.coefficients[source_rows[i] * table.outputs.size() + col];
    }
    return Error::none;
}

const std::vector<float>* isf_row(const Target& target, OamdIsfSlot slot) {
    const auto row = row_index(slot);
    if (!row || target.isf[slot.format].empty()) return nullptr;
    return &target.isf[slot.format][*row];
}
} // namespace ooa::oamd_render
