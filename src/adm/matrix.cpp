// SPDX-License-Identifier: Apache-2.0
#include "matrix.hpp"
#include "xml_arena.hpp"

#include <adm/document.hpp>
#include <adm/elements.hpp>

#include <cmath>

namespace ooa::adm_detail::matrix {
namespace {
using Kind = BindingErrorKind;
using Slots = std::map<std::string, std::size_t>;

// libadm 0.14 leaves Matrix blocks and pack links to the source projection.
std::string reference(const char* kind, const SourceProperty& field, const std::string& path) {
    try {
        return canonical_adm_id(kind, field.value, field.where);
    } catch (const XmlError& error) {
        throw BindingError(Kind::invalid, path + "/" + field.local_name, field.where, error.what());
    }
}

std::size_t slot(const Slots& slots, const SourceProperty& field, const std::string& path) {
    auto id = reference("audioChannelFormat", field, path);
    auto match = slots.find(id);
    if (match == slots.end())
        throw BindingError(Kind::invalid, path + "/" + field.local_name, field.where,
                           id + " outside the referenced DirectSpeakers pack");
    return match->second;
}

struct Gain {
    const SourceProperty *value{}, *unit{};

    double linear(const std::string& path) const {
        if (!value && !unit)
            return 1.;
        if (!value)
            throw BindingError(Kind::invalid, path, unit->where, "gainUnit requires gain");
        auto gain = linear_gain(value->value, unit ? std::string_view(unit->value) : "linear");
        if (!gain)
            throw BindingError(Kind::invalid, path, value->where, "invalid Matrix gain");
        return *gain;
    }
};

bool coefficient_attribute(Row& row, Gain& gain, const SourceProperty& field, const ParsedDocument& doc,
                           const std::string& path) {
    if (field.local_name == "gain")
        gain.value = &field;
    else if (field.local_name == "gainUnit") {
        if (doc.explicit_version.value_or(0) < 2)
            throw BindingError(Kind::invalid, path, field.where,
                               "coefficient gainUnit requires BS.2076-2 or newer");
        gain.unit = &field;
    } else if (field.local_name == "delay") {
        const auto delay = xml_number(field.value);
        if (!delay || *delay < 0.)
            throw BindingError(Kind::invalid, path, field.where, "invalid Matrix delay");
        if (*delay > 0. && !row.positive_delay)
            row.positive_delay = field.where;
    } else
        return false;
    return true;
}

// Direct matrices have one static block per row. The source projection keeps
// every coefficient followed by its own attributes, in document order.
std::pair<std::size_t, Row> read_row(const ParsedDocument& doc, const Properties& properties,
                                     const std::string& id, std::size_t index, const Slots& inputs,
                                     const Slots& outputs, allocation::Budget& budget,
                                     const std::string& path) {
    const auto& channel = doc.elements.at(id);
    if (channel.blocks.empty())
        throw BindingError(Kind::invalid, path, channel.where, "missing Matrix audioBlockFormat");
    const auto& block = channel.blocks.front();
    if (channel.blocks.size() != 1 || block.duration || (block.rtime && block.rtime->seconds != 0))
        throw BindingError(Kind::unsupported, path, block.where, "expected one static Matrix block");
    if (doc.definitions->lookup(adm::parseAudioChannelFormatId(id))->has<adm::Frequency>())
        throw BindingError(Kind::unsupported, path, channel.where, "Matrix channel frequency");

    Row row{index, {}, {}};
    std::optional<std::size_t> output;
    const SourceProperty *matrix{}, *coefficient{}, *importance{};
    Gain block_gain, coefficient_gain;
    auto finish_coefficient = [&] {
        if (coefficient)
            row.coefficients.push_back({slot(inputs, *coefficient, path), coefficient_gain.linear(path)});
    };
    if (const auto fields = properties.find(id); fields != properties.end()) {
        for (const auto* p : fields->second) {
            budget.charge(path, p->where);
            const auto& name = p->local_name;
            const auto* parent = p->parent_property ? &doc.properties[*p->parent_property] : nullptr;
            if (!p->attribute && !parent && p->block_index && p->path == "audioBlockFormat") {
                if (name == "outputChannelFormatIDRef" || name == "outputChannelIDRef") {
                    if (output)
                        throw BindingError(Kind::invalid, path, p->where, "duplicate Matrix output channel");
                    output = slot(outputs, *p, path);
                    continue;
                }
                if (name == "matrix") {
                    if (matrix || p->value.find_first_not_of(" \t\r\n") != std::string::npos)
                        throw BindingError(Kind::invalid, path, p->where,
                                           "duplicate matrix or unexpected text");
                    matrix = p;
                    continue;
                }
                if (name == "gain") {
                    block_gain.value = p;
                    continue;
                }
                if (name == "importance") {
                    if (importance)
                        throw BindingError(Kind::invalid, path, p->where, "duplicate Matrix importance");
                    importance = p;
                    continue;
                }
            } else if (matrix && parent == matrix && !p->attribute && name == "coefficient") {
                finish_coefficient();
                coefficient = p;
                coefficient_gain = {};
                continue;
            } else if (p->attribute && parent) {
                if (parent == block_gain.value && name == "gainUnit") {
                    block_gain.unit = p;
                    continue;
                }
                if (parent == coefficient && coefficient_attribute(row, coefficient_gain, *p, doc, path))
                    continue;
            }
            throw BindingError(Kind::unsupported, path + "/" + name, p->where,
                               "unsupported selected Matrix property");
        }
    }
    finish_coefficient();
    if (importance && xml_number(importance->value) != 10)
        throw BindingError(Kind::unsupported, path, importance->where, "non-default Matrix importance");
    if (!output || row.coefficients.empty())
        throw BindingError(Kind::invalid, path, block.where, "Matrix row requires output and coefficients");
    const double gain = block_gain.linear(path);
    for (auto& term : row.coefficients) {
        term.gain *= gain;
        if (!std::isfinite(term.gain))
            throw BindingError(Kind::invalid, path, block.where, "unrepresentable Matrix gain");
    }
    return {*output, std::move(row)};
}
} // namespace

bool pack_reference(Packs& packs, const ParsedDocument& document, const SourceProperty& field,
                    const std::string& path) {
    const bool input = field.local_name == "inputPackFormatIDRef";
    if (!input && field.local_name != "outputPackFormatIDRef")
        return false;
    auto& id = input ? packs.input : packs.output;
    if (!id.empty())
        throw BindingError(Kind::invalid, path, field.where, "duplicate " + field.local_name);
    id = reference("audioPackFormat", field, path);
    if (!document.definitions->lookup(adm::parseAudioPackFormatId(id)))
        throw BindingError(Kind::invalid, path, field.where, "unresolved " + id);
    if (!id.starts_with("AP_0001"))
        throw BindingError(Kind::unsupported, path, field.where, "expected a DirectSpeakers pack");
    return true;
}

DirectPack compile(const ParsedDocument& doc, const Properties& properties, const std::string& id,
                   const allocation::Pack& channels, const allocation::Pack& inputs,
                   const allocation::Pack& outputs, allocation::Budget& budget, const std::string& path) {
    const auto where = doc.elements.at(id).where;
    if (inputs.empty() || outputs.empty() || channels.size() != outputs.size())
        throw BindingError(Kind::invalid, path, where, "empty pack or inconsistent Matrix dimensions");
    DirectPack result;
    Slots input_slots, output_slots;
    budget.charge(path, where, inputs.size() + outputs.size());
    for (const auto& input : inputs) {
        input_slots.emplace(input.channel, result.inputs.size());
        // BS.2127-1 §5.2.6.1.1: each input UID references the Matrix pack itself.
        result.inputs.push_back({{id}, input.channel});
    }
    for (const auto& output : outputs) {
        budget.charge(path, where, output.packs.size());
        output_slots.emplace(output.channel, result.outputs.size());
        auto& item = result.outputs.emplace_back(output);
        item.packs.insert(item.packs.begin(), id);
    }
    // BS.2127-1 §5.2.6.4: the output references establish a bijection, even
    // when the Matrix and DirectSpeakers packs list their channels differently.
    result.rows.resize(outputs.size());
    for (std::size_t i = 0; i < channels.size(); ++i) {
        const auto& channel = channels[i].channel;
        auto [output, row] = read_row(doc, properties, channel, i, input_slots, output_slots, budget,
                                      path + "/" + channel);
        if (!result.rows[output].coefficients.empty())
            throw BindingError(Kind::invalid, path, doc.elements.at(channel).where,
                               "multiple Matrix rows target " + outputs[output].channel);
        result.rows[output] = std::move(row);
    }
    return result;
}
} // namespace ooa::adm_detail::matrix
