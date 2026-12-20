// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "pack_allocation.hpp"

namespace ooa::adm_detail::matrix {

struct Packs {
    std::string input, output;
};

bool pack_reference(Packs& packs, const ParsedDocument& document, const SourceProperty& field,
                    const std::string& path);

struct Coefficient {
    std::size_t input_slot;
    double gain, start_gain;
    std::optional<std::uint64_t> delay_samples; // Empty if too large to apply to raw PCM.
};
struct Block {
    XmlLocation where;
    ExactSeconds begin, interpolation;
    std::optional<ExactSeconds> end; // Object-relative seconds. An untimed row has one open block.
    double gain{1.}, start_gain{1.};
    std::vector<Coefficient> coefficients;
};
struct Row {
    std::size_t matrix_slot;
    std::vector<Block> blocks;
    std::size_t term_count{}; // Storage required by each raw PCM binding.
};

struct DirectPack {
    allocation::Pack inputs, outputs;
    std::vector<Row> rows; // Indexed by output DirectSpeakers slot.
};

using Properties = std::map<std::string, std::vector<const SourceProperty*>>;
DirectPack compile(const ParsedDocument& document, const Properties& properties, const std::string& id,
                   const allocation::Pack& channels, const allocation::Pack& inputs,
                   const allocation::Pack& outputs, std::uint32_t sample_rate, std::size_t max_time_digits,
                   allocation::Budget& budget, const std::string& path);

} // namespace ooa::adm_detail::matrix
