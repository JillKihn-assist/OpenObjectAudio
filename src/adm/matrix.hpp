// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "pack_allocation.hpp"

#include <set>

namespace ooa::adm_detail::matrix {

struct PackLinks {
    std::string input, output;
    std::set<std::string> encoders, decoders;
};

// BS.2076 permits the association to be authored on either side.
struct Associations {
    std::map<std::string, std::set<std::string>> encoders, decoders;
    void index(const SourceProperty& field);
};

bool pack_reference(PackLinks& packs, const ParsedDocument& document, const SourceProperty& field,
                    const std::string& path);

struct Coefficient {
    std::size_t input_slot;
    double gain, start_gain;
    std::optional<std::uint64_t> delay_samples; // Empty if too large to apply to raw PCM.
    bool inverted{}; // Applied to both gain endpoints of this block.
    double phase_degrees{};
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
    std::size_t term_count{}; // Authored coefficients before any cascade expansion.
    std::size_t widest_block{}; // Maximum number of active terms at one sample.
    std::uint64_t max_delay{};
};

struct Pack {
    std::string id;
    allocation::Pack inputs, outputs;
    std::vector<Row> rows; // DirectSpeakers output order, or Matrix channel order for an encoder.
    std::optional<ExactSeconds> end; // Last timed row end. Absent for an entirely static matrix.
    const Pack* encoder{}; // A decoder's selected encoder in the compiler's pack cache.
};

using Properties = std::map<std::string, std::vector<const SourceProperty*>>;
Pack compile(const ParsedDocument& document, const Properties& properties, const std::string& id,
             const allocation::Pack& channels, const allocation::Pack& inputs,
             const allocation::Pack* outputs, std::uint32_t sample_rate, std::size_t max_time_digits,
             const std::optional<AdmMatrixVariables>& variables, bool fir,
             allocation::Budget& budget, const std::string& path);
void cascade(AdmMatrixTerm& term, const Block& encoder, const Coefficient& input,
             const std::string& channel, const Block& decoder, std::size_t index, const std::string& path);

} // namespace ooa::adm_detail::matrix
