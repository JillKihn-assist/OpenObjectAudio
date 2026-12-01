// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <stdexcept>

namespace ooa::oamd_render {
namespace {
using Label = IsfOutputSpeaker;
using Role = SpeakerRole;

// The qualified native layouts use TS 103 448 Annex A. Its Tl/Tr
// pair occupies the top-side positions. A top-front pair has separate labels.
// No Annex A.2.1 matrix has a wide output.
std::optional<Label> output_label(Role role) {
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
    case Role::wide_left:
    case Role::wide_right: return {};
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
using IndexedLabels = std::vector<std::pair<std::size_t, Label>>;

OamdRenderError read_matrices(std::span<const OamdIsfMatrixView> tables, const IndexedLabels& speakers,
                              std::size_t planes, IsfMatrices& matrices) {
    using Error = OamdRenderError;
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

        auto& matrix = matrices[format];
        if (!matrix.empty()) return Error::invalid_isf_matrix;
        matrix.assign(rows, std::vector<float>(planes));
        for (std::size_t i = 0; i < rows; ++i)
            for (auto [out, col] : columns)
                matrix[i][out] = table.coefficients[source_rows[i] * table.outputs.size() + col];
    }
    return Error::none;
}

} // namespace

OamdRenderError prepare_isf(Target& target, std::span<const OamdIsfMatrixView> tables) {
    using Error = OamdRenderError;
    if (tables.empty()) return Error::none;
    IndexedLabels actual;
    for (std::size_t i = 0; i < target.layout.size(); ++i) {
        if (target.layout[i].role == Role::lfe) continue;
        const auto label = output_label(target.layout[i].role);
        // A target without a matrix renders ISF slots as missing_isf_matrix.
        if (!label) return Error::none;
        actual.emplace_back(i, *label);
    }
    const auto error = read_matrices(tables, actual, target.layout.size(), target.isf);
    if (error != Error::none || target.profile != OamdRenderProfile::ooa_isf_reference_v1) return error;

    auto& reference = target.reference.emplace();
    IndexedLabels labels;
    reference.speakers = panner_speakers(target, {OamdHorizontalZone::all, true});
    for (std::size_t k = 0; k < isf_reference_roles.size(); ++k) {
        const auto role = isf_reference_roles[k];
        labels.emplace_back(k, *output_label(role));
        reference.neutral_sends[k] = point_gains(reference.speakers.positions, coordinate(role));
    }
    return read_matrices(tables, labels, labels.size(), reference.matrices);
}

const std::vector<float>* isf_row(const IsfMatrices& matrices, OamdIsfSlot slot) {
    const auto row = row_index(slot);
    if (!row || matrices[slot.format].empty()) return nullptr;
    return &matrices[slot.format][*row];
}
} // namespace ooa::oamd_render
