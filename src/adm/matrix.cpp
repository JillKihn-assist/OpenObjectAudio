// SPDX-License-Identifier: Apache-2.0
#include "matrix.hpp"
#include "xml_arena.hpp"

#include <adm/document.hpp>
#include <adm/elements.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>

namespace ooa::adm_detail::matrix {
namespace {
using Kind = BindingErrorKind;
using Slots = std::map<std::string, std::size_t>;

struct Layout {
    std::uint32_t sample_rate;
    std::size_t max_time_digits;
    const std::optional<AdmMatrixVariables>& variables;
    bool fir;
    Slots inputs, outputs;
};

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
                           id + " outside the referenced pack");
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

// Keep the authored decimal (including exponents) until the delay has
// been rounded or the phase tested for an exact half-turn. Converting
// 0.035 ms at 100 kHz to double first can round above 3.5 samples.
using Integer = boost::multiprecision::cpp_int;
struct Decimal {
    Integer numerator{}, denominator{1};
};

std::string_view variable(const SourceProperty& field, const Layout& layout, const std::string& path,
                          bool& negate) {
    std::string_view name = field.value;
    negate = name.starts_with('-');
    if (negate) name.remove_prefix(1);
    const auto& vars = *layout.variables;
    const auto it = vars.find(name);
    if (it == vars.end())
        throw BindingError(Kind::unsupported, path + "/" + field.local_name, field.where,
                           "unbound Matrix variable " + field.value);
    return it->second;
}

Decimal decimal(const SourceProperty& field, const Layout& layout, const std::string& path) {
    bool negate = false;
    auto text = field.local_name.ends_with("Var") ? variable(field, layout, path, negate)
                                                  : std::string_view(field.value);
    const auto value = xml_number(text);
    if (!value)
        throw BindingError(Kind::invalid, path, field.where, "invalid Matrix " + field.local_name);
    text.remove_prefix(text.find_first_not_of(" \t\r\n"));
    text = text.substr(0, text.find_last_not_of(" \t\r\n") + 1);
    Decimal d;
    std::size_t digits{};
    bool fraction{};
    std::int64_t scale{};
    const auto e = text.find_first_of("eE");
    for (const char c : text.substr(0, e)) {
        if (c == '.') fraction = true;
        if (c >= '0' && c <= '9') {
            if (++digits > layout.max_time_digits)
                throw BindingError(Kind::resource_limit, path, field.where, "Matrix decimal digit budget");
            d.numerator = d.numerator * 10 + (c - '0');
            scale += fraction;
        }
    }
    if (*value == 0.) return d;
    if (e != text.npos) {
        const char* first = text.data() + e + 1;
        std::int64_t exponent{};
        // The finite nonzero value and significand budget bound the exponent.
        std::from_chars(first + (*first == '+'), text.data() + text.size(), exponent);
        scale -= exponent;
    }
    if ((*value < 0) != negate) d.numerator = -d.numerator;
    if (scale > 0) d.denominator = pow(Integer(10), scale);
    else if (scale < 0) d.numerator *= pow(Integer(10), -scale);
    return d;
}

std::optional<std::uint64_t> delay_samples(const SourceProperty& field, const Layout& layout,
                                           const std::string& path) {
    auto [numerator, denominator] = decimal(field, layout, path);
    if (numerator < 0)
        throw BindingError(Kind::invalid, path, field.where, "negative Matrix delay");
    numerator *= layout.sample_rate;
    denominator *= 1000;
    // BS.2127-1 §6.6.4: nearest sample, breaking ties toward zero.
    const Integer rounded = (2 * numerator + denominator - 1) / (2 * denominator);
    if (rounded > std::numeric_limits<std::uint64_t>::max()) return {};
    return rounded.convert_to<std::uint64_t>();
}

struct Attributes {
    Gain gain;
    const SourceProperty *gain_var{}, *phase{}, *delay{};

    bool add(const SourceProperty& field, const ParsedDocument& doc, const Layout& layout,
             const std::string& path) {
        const auto& key = field.local_name;
        if (key == "gain") gain.value = &field;
        else if (key == "gainUnit") {
            if (doc.explicit_version.value_or(0) < 2)
                throw BindingError(Kind::invalid, path, field.where, "coefficient gainUnit requires BS.2076-2 or newer");
            gain.unit = &field;
        } else if (layout.variables && key == "gainVar") gain_var = &field;
        else {
            const auto set = [&](const SourceProperty*& slot) {
                if (slot)
                    throw BindingError(Kind::invalid, path, field.where, "conflicting Matrix " + key);
                slot = &field;
            };
            if (key == "delay" || (layout.variables && key == "delayVar")) set(delay);
            else if (layout.variables && (key == "phase" || key == "phaseVar")) set(phase);
            else return false;
        }
        return true;
    }

    Coefficient resolve(std::size_t input, const Layout& layout, const std::string& path) const {
        double amplitude;
        if (gain_var) {
            if (gain.value || gain.unit)
                throw BindingError(Kind::invalid, path, gain_var->where, "gainVar requires a linear variable alone");
            bool negate;
            const auto value = variable(*gain_var, layout, path, negate);
            amplitude = *xml_number(value); // Finite values checked once at reader creation.
            if (negate) amplitude = -amplitude;
        } else amplitude = gain.linear(path);

        bool inverted = false;
        double residual{};
        if (phase) {
            const auto [degrees, denominator] = decimal(*phase, layout, path);
            const Integer half = denominator * 180;
            if (!layout.fir && degrees % half != 0)
                throw BindingError(Kind::unsupported, path, phase->where, "Matrix phase requires whole half-turns");
            // Reduce before conversion so large turns and nearly exact
            // half-turns keep the low digits of the authored decimal.
            Integer angle = degrees % (2 * half);
            if (angle > half) angle -= 2 * half;
            if (angle < -half) angle += 2 * half;
            inverted = abs(angle) * 2 > half;
            if (inverted) angle += angle < 0 ? half : -half;
            if (angle != 0)
                residual = boost::multiprecision::cpp_rational(angle, denominator).convert_to<double>();
            if (inverted) amplitude = -amplitude;
        }
        return {input, amplitude, amplitude, delay ? delay_samples(*delay, layout, path) : 0, inverted, residual};
    }
};

// BS.2076-3 §9.3 interpolates coefficient gains and the block gain separately.
// Coefficients can change order. Matching by input channel requires a bijection.
void interpolate(Block& block, const Block& previous, const std::string& path) {
    const auto fail = [&] {
        throw BindingError(Kind::unsupported, path, block.where,
                           "Matrix interpolation requires the same unique input channels");
    };
    if (previous.coefficients.size() != block.coefficients.size())
        fail();
    std::map<std::size_t, double> gains;
    for (const auto& term : previous.coefficients)
        gains.emplace(term.input_slot, term.inverted ? -term.gain : term.gain);
    for (auto& term : block.coefficients) {
        const auto match = gains.find(term.input_slot);
        if (match == gains.end())
            fail();
        // Phase switches at the block boundary. Interpolate the signed
        // linear gain under the new polarity, even at the first sample.
        term.start_gain = term.inverted ? -match->second : match->second;
        gains.erase(match);
    }
    block.start_gain = previous.gain;
}

using Fields = std::span<const SourceProperty* const>;

// The source projection keeps each coefficient followed by its own attributes.
std::optional<std::size_t> read_block(Block& block, const ParsedDocument& doc, const SourceBlock& source,
                                      Fields fields, const Block* previous, const Layout& layout,
                                      const std::string& path) {
    std::optional<std::size_t> output;
    const SourceProperty *matrix{}, *coefficient{}, *importance{};
    Gain block_gain;
    Attributes attributes;
    bool jump{};
    auto finish_coefficient = [&] {
        if (coefficient)
            block.coefficients.push_back(attributes.resolve(slot(layout.inputs, *coefficient, path), layout, path));
    };
    for (const auto* p : fields) {
        const auto& name = p->local_name;
        const auto* parent = p->parent_property ? &doc.properties[*p->parent_property] : nullptr;
        if (!p->attribute && !parent && p->path == "audioBlockFormat") {
            if (name == "outputChannelFormatIDRef" || name == "outputChannelIDRef") {
                if (layout.outputs.empty())
                    throw BindingError(Kind::invalid, path, p->where, "an encoding row has no output reference");
                if (output)
                    throw BindingError(Kind::invalid, path, p->where, "duplicate Matrix output channel");
                output = slot(layout.outputs, *p, path);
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
            if (name == "jumpPosition") {
                jump = p->value == "1"; // Source projection validates the flag.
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
            attributes = {};
            continue;
        } else if (p->attribute && parent) {
            if (parent == block_gain.value && name == "gainUnit") {
                block_gain.unit = p;
                continue;
            }
            if (parent == coefficient && attributes.add(*p, doc, layout, path))
                continue;
        }
        throw BindingError(Kind::unsupported, path + "/" + name, p->where,
                           "unsupported selected Matrix property");
    }
    finish_coefficient();
    if (importance && xml_number(importance->value) != 10)
        throw BindingError(Kind::unsupported, path, importance->where, "non-default Matrix importance");
    if (!output && !layout.outputs.empty())
        throw BindingError(Kind::invalid, path, block.where, "missing Matrix output channel");
    if (block.coefficients.empty())
        throw BindingError(Kind::invalid, path, block.where, "missing Matrix coefficients");
    block.start_gain = block.gain = block_gain.linear(path);
    for (const auto& term : block.coefficients)
        if (!std::isfinite(term.gain * block.gain))
            throw BindingError(Kind::invalid, path, block.where, "unrepresentable Matrix gain");
    if (jump && source.interpolation_length) {
        block.interpolation = source.interpolation_length->seconds;
        if (source.duration && block.interpolation > source.duration->seconds)
            throw BindingError(Kind::invalid, path, source.interpolation_length->where,
                               "Matrix interpolation exceeds block duration");
    }
    if (previous && block.begin == *previous->end) {
        if (!jump)
            block.interpolation = source.duration->seconds;
        if (block.interpolation > 0)
            interpolate(block, *previous, path);
    } else if (block.end)
        block.interpolation = {}; // First block or a gap: hold the target throughout.
    return output;
}

std::pair<std::size_t, Row> read_row(const ParsedDocument& doc, const Properties& properties,
                                     const std::string& id, std::size_t index, const Layout& layout,
                                     allocation::Budget& budget, const std::string& path) {
    const auto& channel = doc.elements.at(id);
    if (channel.blocks.empty())
        throw BindingError(Kind::invalid, path, channel.where, "missing Matrix audioBlockFormat");
    if (doc.definitions->lookup(adm::parseAudioChannelFormatId(id))->has<adm::Frequency>())
        throw BindingError(Kind::unsupported, path, channel.where, "Matrix channel frequency");
    Fields fields;
    if (const auto found = properties.find(id); found != properties.end())
        fields = found->second;
    budget.charge(path, channel.where, fields.size() + channel.blocks.size());
    Row row{index, {}};
    row.blocks.reserve(channel.blocks.size());
    std::optional<std::size_t> output;
    for (std::size_t i = 0; i < channel.blocks.size(); ++i) {
        const auto& source = channel.blocks[i];
        const auto context = path + "/" + (source.id.empty() ? "audioBlockFormat" : source.id);
        auto& block = row.blocks.emplace_back();
        block.where = source.where;
        if (source.rtime)
            block.begin = source.rtime->seconds;
        const auto* previous = i ? &row.blocks[i - 1] : nullptr;
        if (source.duration && source.rtime) {
            block.end = block.begin + source.duration->seconds;
            if (previous && block.begin < *previous->end)
                throw BindingError(Kind::invalid, context, source.rtime->where, "overlapping Matrix blocks");
        } else if (channel.blocks.size() != 1 || source.duration || block.begin != 0)
            throw BindingError(Kind::invalid, context, source.where,
                               "timed Matrix blocks require rtime and duration");
        std::size_t n{};
        while (n < fields.size() && fields[n]->block_index == i)
            ++n;
        if (n < fields.size() && !fields[n]->block_index)
            throw BindingError(Kind::unsupported, path + "/" + fields[n]->local_name, fields[n]->where,
                               "unsupported Matrix channel property");
        const auto target = read_block(block, doc, source, fields.first(n), previous, layout, context);
        row.term_count += block.coefficients.size();
        if (layout.outputs.empty()) {
            row.widest_block = std::max(row.widest_block, block.coefficients.size());
            for (const auto& term : block.coefficients)
                row.max_delay = std::max(row.max_delay, term.delay_samples.value_or(0));
        }
        fields = fields.subspan(n);
        if (output && output != target)
            throw BindingError(Kind::unsupported, context, source.where, "changing Matrix output channel");
        output = target;
    }
    return {output.value_or(index), std::move(row)};
}
} // namespace

void Associations::index(const SourceProperty& field) {
    const bool encode = field.local_name == "encodePackFormatIDRef";
    if (!field.owner_id.starts_with("AP_0002") || (!encode && field.local_name != "decodePackFormatIDRef") ||
        field.parent_property || field.attribute || field.path != "audioPackFormat")
        return;
    try {
        const auto target = canonical_adm_id("audioPackFormat", field.value, field.where);
        const auto& encoder = encode ? target : field.owner_id;
        const auto& decoder = encode ? field.owner_id : target;
        encoders[decoder].insert(encoder);
        decoders[encoder].insert(decoder);
    } catch (const XmlError&) {
        // A malformed reference is diagnosed by pack_reference if its owner is selected.
    }
}

bool pack_reference(PackLinks& packs, const ParsedDocument& document, const SourceProperty& field,
                    const std::string& path) {
    const bool input = field.local_name == "inputPackFormatIDRef";
    const bool encode = field.local_name == "encodePackFormatIDRef";
    const bool association = encode || field.local_name == "decodePackFormatIDRef";
    if (!association && !input && field.local_name != "outputPackFormatIDRef")
        return false;
    auto id = reference("audioPackFormat", field, path);
    if (!document.definitions->lookup(adm::parseAudioPackFormatId(id)))
        throw BindingError(Kind::invalid, path, field.where, "unresolved " + id);
    if (association) {
        if (!id.starts_with("AP_0002") || id == field.owner_id)
            throw BindingError(Kind::invalid, path, field.where, "expected a distinct Matrix pack");
        if (!(encode ? packs.encoders : packs.decoders).insert(id).second)
            throw BindingError(Kind::invalid, path, field.where, "duplicate " + field.local_name);
        return true;
    }
    if (!id.starts_with("AP_0001"))
        throw BindingError(Kind::unsupported, path, field.where, "expected a DirectSpeakers pack");
    auto& target = input ? packs.input : packs.output;
    if (!target.empty())
        throw BindingError(Kind::invalid, path, field.where, "duplicate " + field.local_name);
    target = std::move(id);
    return true;
}

Pack compile(const ParsedDocument& doc, const Properties& properties, const std::string& id,
             const allocation::Pack& channels, const allocation::Pack& inputs,
             const allocation::Pack* outputs, std::uint32_t sample_rate, std::size_t max_time_digits,
             const std::optional<AdmMatrixVariables>& variables, bool fir,
             allocation::Budget& budget, const std::string& path) {
    const auto where = doc.elements.at(id).where;
    if (inputs.empty() || channels.empty() || (outputs && channels.size() != outputs->size()))
        throw BindingError(Kind::invalid, path, where, "empty pack or inconsistent Matrix dimensions");
    Pack result{id};
    Layout layout{sample_rate, max_time_digits, variables, fir};
    budget.charge(path, where, inputs.size() + channels.size());
    for (const auto& input : inputs) {
        layout.inputs.emplace(input.channel, result.inputs.size());
        // BS.2127-1 §5.2.6.1.1: each input UID references the Matrix pack itself.
        result.inputs.push_back({{id}, input.channel});
    }
    if (outputs) {
        for (const auto& output : *outputs) {
            budget.charge(path, where, output.packs.size());
            layout.outputs.emplace(output.channel, result.outputs.size());
            auto& item = result.outputs.emplace_back(output);
            item.packs.insert(item.packs.begin(), id);
        }
    }
    // BS.2127-1 §5.2.6.4: the output references establish a bijection, even
    // when the Matrix and DirectSpeakers packs list their channels differently.
    result.rows.resize(channels.size());
    for (std::size_t i = 0; i < channels.size(); ++i) {
        const auto& channel = channels[i].channel;
        if (layout.inputs.contains(channel))
            throw BindingError(Kind::invalid, path, where, "shared encoding and decoding channel " + channel);
        auto [output, row] = read_row(doc, properties, channel, i, layout, budget, path + "/" + channel);
        if (!result.rows[output].blocks.empty())
            throw BindingError(Kind::invalid, path, doc.elements.at(channel).where,
                               "multiple Matrix rows target " + result.outputs[output].channel);
        result.end = std::max(result.end, row.blocks.back().end);
        result.rows[output] = std::move(row);
    }
    return result;
}

// A static first stage commutes with the decoder's per-input delay. Keep
// the individual taps in decode/encode order, including repeated sources.
void cascade(AdmMatrixTerm& term, const Block& encoder, const Coefficient& input,
             const std::string& channel, const Block& decoder, std::size_t index, const std::string& path) {
    const auto& output = decoder.coefficients[index];
    if (!input.delay_samples ||
        *input.delay_samples > std::numeric_limits<std::uint64_t>::max() - *output.delay_samples)
        throw BindingError(Kind::resource_limit, path + "/" + channel + "/delay", encoder.where,
                           "Matrix cascade delay exceeds the sample counter range");
    const auto scale = input.gain * encoder.gain;
    term.coefficient_gain = scale * output.gain;
    term.start_coefficient_gain = scale * output.start_gain;
    term.gain = term.coefficient_gain * decoder.gain;
    if (!std::isfinite(term.coefficient_gain) || !std::isfinite(term.start_coefficient_gain) ||
        !std::isfinite(term.gain))
        throw BindingError(Kind::invalid, path + "/" + channel, decoder.where,
                           "unrepresentable Matrix cascade gain");
    term.delay_samples = *input.delay_samples + *output.delay_samples;
    term.encoding = AdmMatrixEncoding{channel, index, input.gain, encoder.gain, *input.delay_samples,
                                      output.gain, output.start_gain, *output.delay_samples};
}
} // namespace ooa::adm_detail::matrix
