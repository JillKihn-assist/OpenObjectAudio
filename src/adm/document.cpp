// SPDX-License-Identifier: Apache-2.0
#include "xml_arena.hpp"

#include <adm/common_definitions.hpp>
#include <adm/private/xml_parser.hpp>
#include <adm/private/rapidxml_utils.hpp>

#include <algorithm>
#include <deque>
#include <set>
#include <unordered_set>

namespace ooa::adm_detail {
namespace {

using Text = std::string_view;
constexpr Text silence = "ATU_00000000";
constexpr char separator = '\x1f';
Text trim(Text text) {
    constexpr Text ws = " \t\r\n";
    auto first = text.find_first_not_of(ws);
    if (first == text.npos)
        return {};
    return text.substr(first, text.find_last_not_of(ws) - first + 1);
}

template <auto Parse> std::string canonical(Text text) {
    return adm::formatId(Parse(std::string(trim(text))));
}
struct ElementType {
    Text element, id_attr, ref_field;
    std::string (*id)(Text);
};
constexpr ElementType types[] = {
    {"audioProgramme", "audioProgrammeID", "audioProgrammeIDRef", canonical<adm::parseAudioProgrammeId>},
    {"audioContent", "audioContentID", "audioContentIDRef", canonical<adm::parseAudioContentId>},
    {"audioObject", "audioObjectID", "audioObjectIDRef", canonical<adm::parseAudioObjectId>},
    {"audioPackFormat", "audioPackFormatID", "audioPackFormatIDRef", canonical<adm::parseAudioPackFormatId>},
    {"audioChannelFormat", "audioChannelFormatID", "audioChannelFormatIDRef",
     canonical<adm::parseAudioChannelFormatId>},
    {"audioTrackUID", "UID", "audioTrackUIDRef", canonical<adm::parseAudioTrackUidId>},
    {"audioTrackFormat", "audioTrackFormatID", "audioTrackFormatIDRef",
     canonical<adm::parseAudioTrackFormatId>},
    {"audioStreamFormat", "audioStreamFormatID", "audioStreamFormatIDRef",
     canonical<adm::parseAudioStreamFormatId>}};

bool one_of(Text value, std::initializer_list<Text> values) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

Text attr_value(Node& n, const char* key) {
    if (auto* a = n.first_attribute(key))
        return a->value();
    return {};
}

std::string avs_id(Text value) {
    value = trim(value);
    if (value.size() != 13 || !value.starts_with("AVS_") || value[8] != '_')
        throw std::invalid_argument("invalid alternativeValueSetID");
    std::string out(value);
    for (std::size_t i = 4; i < out.size(); ++i) {
        if (i == 8)
            continue;
        if ('A' <= out[i] && out[i] <= 'F')
            out[i] += 'a' - 'A';
        else if (!(('0' <= out[i] && out[i] <= '9') || ('a' <= out[i] && out[i] <= 'f')))
            throw std::invalid_argument("invalid alternativeValueSetID digit");
    }
    return out;
}

bool is_reference(Text parent, Text field) {
    if (parent == "audioProgramme")
        return one_of(field, {"audioContentIDRef", "alternativeValueSetIDRef"});
    if (parent == "audioContent")
        return one_of(field, {"audioObjectIDRef", "alternativeValueSetIDRef"});
    if (parent == "audioObject")
        return one_of(field, {"audioObjectIDRef", "audioPackFormatIDRef", "audioTrackUIDRef",
                              "audioComplementaryObjectIDRef"});
    if (parent == "audioPackFormat")
        return one_of(field, {"audioPackFormatIDRef", "audioChannelFormatIDRef"});
    if (parent == "audioTrackUID")
        return one_of(field, {"audioChannelFormatIDRef", "audioTrackFormatIDRef", "audioPackFormatIDRef"});
    if (parent == "audioTrackFormat")
        return field == "audioStreamFormatIDRef";
    if (parent == "audioStreamFormat")
        return one_of(field, {"audioChannelFormatIDRef", "audioPackFormatIDRef", "audioTrackFormatIDRef"});
    return false;
}

std::string reference_id(Text field, Text value) {
    if (field == "alternativeValueSetIDRef")
        return avs_id(value);
    if (field == "audioComplementaryObjectIDRef")
        return canonical<adm::parseAudioObjectId>(value);
    for (const auto& type : types)
        if (field == type.ref_field)
            return type.id(value);
    throw std::logic_error("unknown reference field");
}

template <class Fn> auto located(XmlLocation where, Fn fn) -> decltype(fn()) {
    try {
        return fn();
    } catch (const XmlError&) {
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        throw XmlError(XmlErrorKind::invalid, where, e.what());
    }
}

struct Projector {
    XmlArena& arena;
    ParsedDocument& out;
    const XmlLimits& limits;
    std::map<std::string, Node*> uids;
    std::set<std::string> avs;

    void invalid(const void* item, const std::string& reason) {
        throw XmlError(XmlErrorKind::invalid, arena.origin(item), reason);
    }

    void require_version(unsigned minimum, Text owner, Text field, const void* item) {
        if (out.explicit_version.value_or(0) < minimum)
            invalid(item, std::string(owner) + "/" + std::string(field) + " requires BS.2076-" +
                              std::to_string(minimum) + " or newer");
    }

    // Inspect authored fields before libadm supplies defaults or links the graph.
    void check_version(Text owner, Text parent, Node& n) {
        const Text field = n.name();
        if (parent == "audioBlockFormat") {
            const bool objects = owner.starts_with("AC_0003"), matrix = owner.starts_with("AC_0002");
            if (one_of(field, {"headLocked", "headphoneVirtualise"}) ||
                (!objects && one_of(field, {"gain", "importance"})))
                require_version(2, owner, field, &n);
            if (field == "gain") {
                if (const auto* unit = n.first_attribute("gainUnit"))
                    require_version(2, owner, "gain/gainUnit", unit);
            }
            if (field == "jumpPosition") {
                if (!objects)
                    require_version(matrix ? 2 : 3, owner, field, &n);
                const auto* length = n.first_attribute("interpolationLength");
                if (length && Text(length->value()).find('S') != Text::npos)
                    require_version(3, owner, "jumpPosition/interpolationLength", length);
            }
            if (field == "cartesian" && owner.starts_with("AC_0001"))
                require_version(3, owner, field, &n);
        } else if ((parent == "audioObject" &&
                    one_of(field, {"gain", "mute", "positionOffset", "headLocked", "alternativeValueSet",
                                   "audioObjectLabel", "audioComplementaryObjectGroupLabel"})) ||
                   (parent == "audioProgramme" &&
                    one_of(field, {"alternativeValueSetIDRef", "audioProgrammeLabel", "authoringInformation"})) ||
                   (parent == "audioContent" &&
                    one_of(field, {"alternativeValueSetIDRef", "audioContentLabel"})) ||
                   (parent == "audioTrackUID" && field == "audioChannelFormatIDRef")) {
            require_version(2, owner, field, &n);
        } else if (parent == "audioObject" && field == "audioObjectInteraction") {
            for (auto* range = n.first_node("gainInteractionRange"); range;
                 range = range->next_sibling("gainInteractionRange")) {
                if (const auto* unit = range->first_attribute("gainUnit"))
                    require_version(2, owner, "audioObjectInteraction/gainInteractionRange/gainUnit", unit);
            }
        } else if (parent == "audioFormatExtended" && one_of(field, {"tagList", "profileList"})) {
            require_version(3, parent, field, &n);
        }
    }

    std::size_t property(const std::string& owner, const std::string& alt, std::optional<std::size_t> block,
                         Text path, Text name, Text value, const void* item, PropertyKind kind,
                         bool attribute = false, std::optional<std::size_t> parent = {}) {
        auto split = name.find(separator);
        Text uri = attribute ? Text{} : Text(arena.uri);
        if (split != name.npos) {
            uri = name.substr(0, split);
            name.remove_prefix(split + 1);
            kind = PropertyKind::foreign_extension;
        }
        out.properties.push_back({owner, alt, block, std::string(path), std::string(uri), std::string(name),
                                  std::string(value), arena.origin(item), kind, attribute, parent});
        return out.properties.size() - 1;
    }

    std::optional<SourceTime> time(Node& n, const char* key, bool short_form = false) {
        auto* a = n.first_attribute(key);
        if (!a)
            return {};
        auto result = parse_source_time(trim(a->value()), short_form, out.explicit_version.value_or(0),
                                        limits, arena.origin(a));
        result.text = a->value();
        n.remove_attribute(a);
        return result;
    }

    // Only attributes consumed by the source projection or selected typed values
    // bypass property reporting. Context matters, e.g. bound on an Objects position.
    void attributes(Node& n, const std::string& owner, std::optional<std::size_t> block, Text path,
                    std::initializer_list<Text> known, const std::string& alt = {}) {
        for (auto* a = n.first_attribute(); a; a = a->next_attribute()) {
            if (!one_of(a->name(), known))
                property(owner, alt, block, path, a->name(), a->value(), a, PropertyKind::processing, true);
        }
    }

    void opaque(Node& n, const std::string& owner, std::optional<std::size_t> block, Text path,
                const std::string& alt = {}) {
        const Text name = n.name();
        const bool descriptive =
            (path == "audioProgramme" && one_of(name, {"audioProgrammeLabel", "loudnessMetadata"})) ||
            (path == "audioContent" && one_of(name, {"audioContentLabel", "loudnessMetadata", "dialogue"})) ||
            (path == "audioObject" &&
             one_of(name, {"audioObjectLabel", "audioComplementaryObjectGroupLabel"})) ||
            (path == "audioFormatExtended" && one_of(name, {"profileList", "tagList"}));
        const auto kind = descriptive ? PropertyKind::descriptive : PropertyKind::processing;
        struct Pending {
            Node* node;
            std::optional<std::size_t> parent;
        };
        std::vector<Pending> pending{{&n, {}}};
        while (!pending.empty()) {
            const auto [node, parent] = pending.back();
            pending.pop_back();
            const auto index =
                property(owner, alt, block, path, node->name(), node->value(), node, kind, false, parent);
            const auto inherited = out.properties[index].kind;
            for (auto* attr = node->first_attribute(); attr; attr = attr->next_attribute())
                property(owner, alt, block, path, attr->name(), attr->value(), attr, inherited, true, index);
            if (node->first_node()) {
                for (auto* child = node->last_node(); child; child = child->previous_sibling())
                    pending.push_back({child, index});
            }
        }
    }

    void scalar(Node& n, bool normalize = true) {
        if (n.first_node())
            invalid(&n, std::string(n.name()) + " contains child elements");
        if (normalize) {
            Text raw(n.value(), n.value_size()), value = trim(raw);
            if (raw.size() != value.size())
                n.value(arena.copy(value), value.size());
        }
    }

    void block(Node& n, const std::string& owner, SourceElement& def) {
        const std::size_t index = def.blocks.size();
        if (!trim(n.value()).empty())
            invalid(&n, "unexpected text in audioBlockFormat");
        SourceBlock b;
        b.where = arena.origin(&n);
        if (auto* id = n.first_attribute("audioBlockFormatID")) {
            auto parsed = located(arena.origin(id), [&] {
                return adm::parseAudioBlockFormatId(std::string(trim(id->value())));
            });
            b.id = adm::formatId(parsed);
            // AB_yyyyxxxx_zzzzzzzz belongs to AC_yyyyxxxx. The counter is one-based.
            if (Text(b.id).substr(3, 8) != Text(owner).substr(3) ||
                parsed.get<adm::AudioBlockFormatIdCounter>().get() != index + 1)
                invalid(id,
                        "block ID " + b.id + " disagrees with channel " + owner + " or its block sequence");
            id->value(arena.copy(b.id));
        }
        b.rtime = time(n, "rtime");
        b.duration = time(n, "duration");
        attributes(n, owner, index, "audioBlockFormat", {"audioBlockFormatID"});
        const bool objects = owner.starts_with("AC_0003");
        const bool direct = owner.starts_with("AC_0001");
        const bool hoa = owner.starts_with("AC_0004");
        const bool typed_positions = objects || direct;
        const bool typed_block = typed_positions || hoa || owner.starts_with("AC_0005");
        std::set<std::pair<std::string, std::string>> positions;
        std::optional<bool> cartesian;
        Node* nominal_y = nullptr;
        Attribute* vertical_lock = nullptr;
        for (auto* child = n.first_node(); child; child = child->next_sibling()) {
            const Text field = child->name();
            check_version(owner, "audioBlockFormat", *child);
            // Common, Objects and HOA controls have distinct typed consumers. Text
            // normalization happens before projecting the value or linking the graph.
            const bool control =
                (typed_block && field == "importance") ||
                ((objects || direct || hoa) && field == "headLocked") ||
                ((objects || hoa) && field == "screenRef") || (typed_positions && field == "cartesian") ||
                (objects &&
                 one_of(field, {"width", "height", "depth", "diffuse", "channelLock", "objectDivergence"})) ||
                (hoa && one_of(field, {"order", "degree", "nfcRefDist", "normalization", "equation"}));
            if (control || one_of(field, {"jumpPosition", "gain"}) ||
                (typed_positions && field == "position") || (direct && field == "speakerLabel"))
                scalar(*child, !one_of(field, {"speakerLabel", "equation"}));
            if (typed_positions && field == "position") {
                auto coord = attr_value(*child, "coordinate"), bound = attr_value(*child, "bound");
                if (!positions.emplace(coord, bound).second)
                    invalid(child, "duplicate position coordinate and bound");
                const bool is_cartesian = one_of(coord, {"X", "Y", "Z"});
                if (cartesian && *cartesian != is_cartesian)
                    invalid(child, "mixed position coordinate systems");
                cartesian = is_cartesian;
                if (direct && is_cartesian) {
                    if (coord == "Y" && bound.empty())
                        nominal_y = child;
                    if (auto* lock = child->first_attribute("screenEdgeLock")) {
                        if (!bound.empty() || coord == "Y")
                            invalid(lock, "Cartesian screenEdgeLock requires a nominal X or Z position");
                        if (coord == "Z")
                            vertical_lock = lock;
                    }
                }
                if (direct)
                    attributes(*child, owner, index, "audioBlockFormat/position", {"coordinate", "bound"});
                else
                    attributes(*child, owner, index, "audioBlockFormat/position", {"coordinate"});
            } else if (field == "jumpPosition") {
                if (auto* duplicate = child->next_sibling("jumpPosition"))
                    invalid(duplicate, "duplicate jumpPosition in audioBlockFormat");
                if (!one_of(child->value(), {"0", "1"}))
                    invalid(child, "jumpPosition requires 0 or 1");
                b.interpolation_length = time(*child, "interpolationLength", true);
                if (!objects)
                    property(owner, {}, index, "audioBlockFormat", field, child->value(), child,
                             PropertyKind::processing);
                attributes(*child, owner, index, "audioBlockFormat/jumpPosition", {});
            } else if (field == "gain") {
                if (auto* duplicate = child->next_sibling("gain"))
                    invalid(duplicate, "duplicate gain in audioBlockFormat");
                if (typed_block) {
                    attributes(*child, owner, index, "audioBlockFormat/gain", {"gainUnit"});
                } else {
                    located(arena.origin(child), [&] { return adm::xml::parseGain(child); });
                    opaque(*child, owner, index, "audioBlockFormat");
                }
            } else if (direct && field == "speakerLabel") {
                b.speaker_labels.emplace_back(child->value(), child->value_size());
                attributes(*child, owner, index, "audioBlockFormat/speakerLabel", {});
            } else if (control) {
                attributes(*child, owner, index, std::string("audioBlockFormat/") + child->name(), {});
                // Typed controls must be examined by the selected-profile gate.
                property(owner, {}, index, "audioBlockFormat", field, child->value(), child,
                         PropertyKind::processing);
            } else {
                opaque(*child, owner, index, "audioBlockFormat");
            }
        }
        if (cartesian) {
            const auto has_axis = [&](const std::string& axis) { return positions.contains({axis, ""}); };
            if (!has_axis(*cartesian ? "X" : "azimuth") || !has_axis(*cartesian ? "Y" : "elevation"))
                invalid(&n, "position lacks a required unbounded coordinate");
            for (const auto& [axis, bound] : positions) {
                // BS.2076-3 Table A1-14 allows bounds on the implicit Z = 0.
                if (!bound.empty() && !has_axis(axis) && !(direct && axis == "Z"))
                    invalid(&n, "position bound lacks its coordinate value");
            }
            // BS.2076-3 §5.4.3.1 assigns the vertical lock to Z. The pinned
            // libadm reads it from Y. Adapt only the graph parser's DOM.
            if (vertical_lock) {
                vertical_lock->parent()->remove_attribute(vertical_lock);
                nominal_y->append_attribute(vertical_lock);
            }
            auto* flag = n.first_node("cartesian");
            if (flag && Text(flag->value()) != (*cartesian ? "1" : "0"))
                invalid(flag, "cartesian flag disagrees with coordinates");
        }
        def.blocks.push_back(std::move(b));
    }

    void project(Node& n, const ElementType& type) {
        auto* key = n.first_attribute(type.id_attr.data());
        if (!key)
            invalid(&n, "missing " + std::string(type.id_attr));
        auto id = located(arena.origin(key), [&] { return type.id(key->value()); });
        if (id == silence)
            invalid(key, "silent UID cannot define a physical track");
        if (id.find_first_not_of("_0", id.find('_')) == id.npos)
            invalid(key, "undefined source ID " + id);
        key->value(arena.copy(id));
        auto [it, inserted] = out.elements.try_emplace(id);
        if (!inserted)
            invalid(key, "duplicate ADM ID " + id);
        auto& def = it->second;
        def.where = arena.origin(&n);
        const auto parent = type.element;
        if (!trim(n.value()).empty())
            invalid(&n, "unexpected text in " + std::string(parent));
        if (parent == "audioTrackUID")
            uids.emplace(id, &n);
        if (parent == "audioProgramme" || parent == "audioObject") {
            def.start = time(n, "start");
            if (parent == "audioProgramme")
                def.end = time(n, "end");
            else
                def.duration = time(n, "duration");
        }
        const std::string name_attr = std::string(parent) + "Name";
        for (auto* a = n.first_attribute(); a; a = a->next_attribute()) {
            const Text attr = a->name();
            if (attr == type.id_attr || (parent != "audioTrackUID" && attr == name_attr))
                continue;
            if ((parent == "audioPackFormat" || parent == "audioChannelFormat") &&
                one_of(attr, {"typeLabel", "typeDefinition"}))
                continue;
            if ((parent == "audioTrackFormat" || parent == "audioStreamFormat") &&
                one_of(attr, {"formatLabel", "formatDefinition"}))
                continue;
            if (parent == "audioTrackUID" && one_of(attr, {"bitDepth", "sampleRate"}))
                continue;
            const bool language = (parent == "audioProgramme" && attr == "audioProgrammeLanguage") ||
                                  (parent == "audioContent" && attr == "audioContentLanguage");
            property(id, {}, {}, parent, attr, a->value(), a,
                     language ? PropertyKind::descriptive : PropertyKind::processing, true);
        }
        std::set<Text> frequencies, offsets;
        for (auto* child = n.first_node(); child;) {
            auto* next = child->next_sibling();
            const Text field = child->name();
            check_version(id, parent, *child);
            if (is_reference(parent, field)) {
                scalar(*child);
                auto target =
                    located(arena.origin(child), [&] { return reference_id(field, child->value()); });
                if (parent == "audioTrackUID" && field == "audioTrackFormatIDRef" &&
                    target == unassigned_track_format) {
                    if (def.unassigned_track)
                        invalid(child, "duplicate unassigned track marker in " + id);
                    def.unassigned_track = arena.origin(child);
                    attributes(*child, id, {}, field, {});
                    n.remove_node(child);
                    child = next;
                    continue;
                }
                def.references.push_back({std::string(field), target, arena.origin(child)});
                child->value(arena.copy(target));
                attributes(*child, id, {}, field, {});
                if (field == "audioTrackUIDRef" && target == silence)
                    n.remove_node(child);
            } else if (parent == "audioChannelFormat" && field == "audioBlockFormat") {
                block(*child, id, def);
            } else if (parent == "audioChannelFormat" && field == "frequency") {
                scalar(*child);
                if (!frequencies.insert(attr_value(*child, "typeDefinition")).second)
                    invalid(child, "duplicate frequency type");
                attributes(*child, id, {}, field, {"typeDefinition"});
            } else if (parent == "audioObject" && (field == "gain" || field == "mute")) {
                scalar(*child);
                if (field == "gain")
                    attributes(*child, id, {}, field, {"gainUnit"});
                else
                    attributes(*child, id, {}, field, {});
            } else if (parent == "audioObject" && field == "positionOffset") {
                scalar(*child);
                if (!offsets.insert(attr_value(*child, "coordinate")).second)
                    invalid(child, "duplicate positionOffset coordinate");
                opaque(*child, id, {}, parent);
            } else if (parent == "audioObject" && field == "alternativeValueSet") {
                auto alt = located(arena.origin(child),
                                   [&] { return avs_id(attr_value(*child, "alternativeValueSetID")); });
                if (alt.substr(4, 4) != id.substr(3) || !avs.insert(alt).second)
                    invalid(child, "duplicate or mismatched AVS ID");
                opaque(*child, id, {}, parent, alt);
            } else
                opaque(*child, id, {}, parent);
            child = next;
        }
        if (def.unassigned_track) {
            for (const auto& ref : def.references)
                if (one_of(ref.field, {"audioTrackFormatIDRef", "audioChannelFormatIDRef"}))
                    throw XmlError(XmlErrorKind::invalid, ref.where,
                                   "track conflicts with unassigned UID " + id);
        }
    }

    void merge(std::span<const ChnaEntry> chna) {
        std::set<std::string> rows;
        for (const auto& c : chna) {
            const XmlLocation where{0, 0, 0, c.row};
            const auto id = located(where, [&] { return canonical<adm::parseAudioTrackUidId>(c.uid); });
            if (id == silence || !rows.insert(id).second)
                throw XmlError(XmlErrorKind::invalid, where, "silent or duplicate CHNA UID " + id);
            auto [it, inserted] = uids.try_emplace(id, nullptr);
            if (inserted) {
                it->second = arena.add(*arena.root, "audioTrackUID", where);
                arena.attribute(*it->second, "UID", id, where);
                out.elements[id].where = where;
            }
            auto& def = out.elements.at(id);
            const bool direct = c.track_ref.starts_with("AC_");
            const char* track_field = direct ? "audioChannelFormatIDRef" : "audioTrackFormatIDRef";
            Text track = c.track_ref;
            if (direct) {
                if (!track.ends_with("_00"))
                    throw XmlError(XmlErrorKind::invalid, where, "invalid CHNA AC suffix");
                track.remove_suffix(3);
            }
            const auto target = located(where, [&] { return reference_id(track_field, track); });
            auto merge_ref = [&](const char* field, const std::string& value) {
                for (const auto& ref : def.references) {
                    if (ref.field == field) {
                        if (ref.id != value)
                            throw XmlError(XmlErrorKind::invalid, where,
                                           "CHNA reference conflicts with XML UID " + id);
                        return;
                    }
                }
                auto* child = arena.add(*it->second, field, where);
                child->value(arena.copy(value));
                def.references.push_back({field, value, where});
            };
            const bool unused = target == unassigned_track_format;
            for (const auto& ref : def.references)
                if (ref.field == (direct ? "audioTrackFormatIDRef" : "audioChannelFormatIDRef") ||
                    (unused && ref.field == track_field))
                    throw XmlError(XmlErrorKind::invalid, where,
                                   "CHNA track conflicts with XML UID " + id);
            if (unused) {
                if (!def.unassigned_track)
                    def.unassigned_track = where;
            } else {
                if (def.unassigned_track)
                    throw XmlError(XmlErrorKind::invalid, where,
                                   "CHNA track conflicts with unassigned XML UID " + id);
                merge_ref(track_field, target);
            }
            if (!c.pack_ref.empty()) {
                const auto pack =
                    located(where, [&] { return canonical<adm::parseAudioPackFormatId>(c.pack_ref); });
                merge_ref("audioPackFormatIDRef", pack);
            }
            out.chna.push_back(c);
        }
    }
};

// Work counts each vertex visit along every distinct downstream AO/AP path,
// summed over the possible starting vertices used by libadm's cycle checks.
void check_graph(const ParsedDocument& out, const adm::Document& common, const XmlLimits& limits) {
    struct Vertex {
        XmlLocation where;
        std::vector<std::size_t> parents;
        std::size_t remaining{}, depth{1}, visits{1};
    };
    std::map<std::string, std::size_t> indices;
    std::vector<Vertex> vertices;
    std::vector<std::string> ids;
    const auto index = [&](const std::string& id, XmlLocation where) {
        auto [it, inserted] = indices.try_emplace(id, vertices.size());
        if (inserted) {
            ids.push_back(id);
            vertices.push_back({where, {}});
        }
        return it->second;
    };
    for (const auto& [id, e] : out.elements) {
        if (id.starts_with("AO_") || id.starts_with("AP_"))
            index(id, e.where);
    }
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto edge = [&](const std::string& target, XmlLocation where) {
            const auto child = index(target, where);
            vertices[child].parents.push_back(i);
            ++vertices[i].remaining;
        };
        if (auto src = out.elements.find(ids[i]); src != out.elements.end()) {
            const Text field = src->first.starts_with("AO_") ? "audioObjectIDRef" : "audioPackFormatIDRef";
            for (const auto& ref : src->second.references)
                if (ref.field == field)
                    edge(ref.id, ref.where);
        } else if (ids[i].starts_with("AP_")) {
            if (auto pack = common.lookup(adm::parseAudioPackFormatId(ids[i]))) {
                for (const auto& sub : pack->getReferences<adm::AudioPackFormat>())
                    edge(adm::formatId(sub->get<adm::AudioPackFormatId>()), vertices[i].where);
            }
        }
    }
    std::deque<std::size_t> ready;
    for (std::size_t i = 0; i < vertices.size(); ++i)
        if (!vertices[i].remaining)
            ready.push_back(i);
    std::size_t work = 0, complete = 0;
    const auto add = [&](std::size_t& value, std::size_t increment, XmlLocation where) {
        if (increment > limits.max_expanded_paths - value)
            throw XmlError(XmlErrorKind::resource_limit, where, "ADM graph path budget");
        value += increment;
    };
    while (!ready.empty()) {
        auto& v = vertices[ready.front()];
        ready.pop_front();
        ++complete;
        if (v.depth > limits.max_graph_depth)
            throw XmlError(XmlErrorKind::resource_limit, v.where, "ADM graph depth budget");
        add(work, v.visits, v.where);
        for (auto p : v.parents) {
            auto& parent = vertices[p];
            parent.depth = std::max(parent.depth, v.depth + 1);
            add(parent.visits, v.visits, parent.where);
            if (!--parent.remaining)
                ready.push_back(p);
        }
    }
    if (complete != vertices.size()) {
        auto v =
            std::find_if(vertices.begin(), vertices.end(), [](const Vertex& v) { return v.remaining != 0; });
        throw XmlError(XmlErrorKind::invalid, v->where, "cyclic ADM object or pack references");
    }
}

template <class T, class Id>
void collect_common(const adm::Document& doc, std::unordered_set<std::string>& ids) {
    for (const auto& e : doc.getElements<T>())
        ids.emplace(adm::formatId(e->template get<Id>()));
}
} // namespace

std::string canonical_adm_id(std::string_view kind, std::string_view value, XmlLocation where) {
    if (kind == "audioBlockFormat")
        return located(where, [&] { return canonical<adm::parseAudioBlockFormatId>(value); });
    for (const auto& type : types)
        if (kind == type.element || kind == type.ref_field)
            return located(where, [&] { return type.id(value); });
    throw XmlError(XmlErrorKind::unsupported, where, "unsupported ADM identifier " + std::string(kind));
}

ParsedDocument parse_document(std::string axml, std::span<const ChnaEntry> chna, const XmlLimits& limits) {
    ParsedDocument out;
    out.axml = std::move(axml);
    XmlArena arena;
    if (!out.axml.empty())
        read_xml(arena, out.axml, limits);
    else {
        if (chna.empty())
            throw XmlError(XmlErrorKind::invalid, {}, "missing AXML and CHNA");
        arena.root = arena.add(arena.dom, "audioFormatExtended", {});
    }
    Projector p{arena, out, limits};
    if (!trim(arena.root->value()).empty())
        p.invalid(arena.root, "unexpected text in audioFormatExtended");
    if (auto* a = arena.root->first_attribute("version")) {
        Text v = a->value();
        constexpr Text prefix = "ITU-R_BS.2076-";
        if (v.size() != prefix.size() + 1 || !v.starts_with(prefix) || v.back() < '0' || v.back() > '3')
            throw XmlError(XmlErrorKind::unsupported, arena.origin(a),
                           "unsupported ADM version " + std::string(v));
        out.explicit_version = static_cast<unsigned>(v.back() - '0');
    }
    p.attributes(*arena.root, {}, {}, "audioFormatExtended", {"version"});
    for (auto* n = arena.root->first_node(); n; n = n->next_sibling()) {
        p.check_version({}, "audioFormatExtended", *n);
        auto t = std::find_if(std::begin(types), std::end(types),
                              [&](const auto& t) { return t.element == n->name(); });
        if (t != std::end(types))
            p.project(*n, *t);
        else
            p.opaque(*n, {}, {}, "audioFormatExtended");
    }
    p.merge(chna);
    auto definitions = adm::getCommonDefinitions();
    std::unordered_set<std::string> known(p.avs.begin(), p.avs.end());
    collect_common<adm::AudioPackFormat, adm::AudioPackFormatId>(*definitions, known);
    collect_common<adm::AudioChannelFormat, adm::AudioChannelFormatId>(*definitions, known);
    collect_common<adm::AudioTrackFormat, adm::AudioTrackFormatId>(*definitions, known);
    collect_common<adm::AudioStreamFormat, adm::AudioStreamFormatId>(*definitions, known);
    for (const auto& [id, e] : out.elements) {
        for (const auto& r : e.references) {
            if (r.id != silence && !out.elements.contains(r.id) && !known.contains(r.id))
                throw XmlError(XmlErrorKind::invalid, r.where, "unresolved " + r.id + " in " + id);
        }
    }
    check_graph(out, *definitions, limits);
    try {
        adm::xml::XmlParser::buildGraphFromRoot(arena.root, definitions);
    } catch (const adm::xml::DomError& e) {
        throw XmlError(XmlErrorKind::invalid, arena.origin(e.item), e.what());
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        throw XmlError(XmlErrorKind::invalid, {}, e.what());
    }
    out.definitions = std::move(definitions);
    return out;
}

std::optional<std::string> default_programme_id(const ParsedDocument& document) {
    // Canonical programme IDs have a fixed-width hexadecimal suffix.
    const auto first = document.elements.lower_bound("APR_");
    if (first != document.elements.end() && first->first.starts_with("APR_"))
        return first->first;
    return std::nullopt;
}
} // namespace ooa::adm_detail
