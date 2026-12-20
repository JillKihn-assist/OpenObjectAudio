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
    double gain;
};
struct Row {
    std::size_t matrix_slot;
    std::vector<Coefficient> coefficients;
    std::optional<XmlLocation> positive_delay; // Only raw PCM needs delay processing.
};

struct DirectPack {
    allocation::Pack inputs, outputs;
    std::vector<Row> rows; // Indexed by output DirectSpeakers slot.
};

using Properties = std::map<std::string, std::vector<const SourceProperty*>>;
DirectPack compile(const ParsedDocument& document, const Properties& properties, const std::string& id,
                   const allocation::Pack& channels, const allocation::Pack& inputs,
                   const allocation::Pack& outputs, allocation::Budget& budget, const std::string& path);

} // namespace ooa::adm_detail::matrix
