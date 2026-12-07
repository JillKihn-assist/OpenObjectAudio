// SPDX-License-Identifier: Apache-2.0
#include "binding.hpp"
#include "../adm_screen.hpp"
#include "pack_allocation.hpp"

#include <adm/document.hpp>
#include <adm/elements.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>

namespace ooa::adm_detail {

BindingError::BindingError(BindingErrorKind cause, std::string path, XmlLocation where, std::string detail)
    : std::runtime_error(path + ": " + detail), kind(cause), path(std::move(path)), where(where) {}

std::optional<double> xml_number(std::string_view value) {
    constexpr std::string_view whitespace = " \t\r\n";
    auto begin = value.find_first_not_of(whitespace);
    if (begin == value.npos)
        return {};
    value = value.substr(begin, value.find_last_not_of(whitespace) - begin + 1);
    if (value.starts_with('+')) {
        value.remove_prefix(1);
        if (value.starts_with('-'))
            return {};
    }
    double result{};
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(result))
        return {};
    return result;
}

namespace {
using Kind = BindingErrorKind;
using Bounds = std::vector<ObjectBound>;
constexpr auto silence_uid = "ATU_00000000";

template <class E> std::string id_of(const std::shared_ptr<E>& element) {
    return adm::formatId(element->template get<typename E::id_type>());
}

std::uint64_t frames_ceil(const ExactSeconds& time, std::uint32_t rate, const std::string& path,
                          XmlLocation where) {
    auto scaled = time * ExactSeconds(rate);
    boost::multiprecision::cpp_int frames =
        (scaled.numerator() + scaled.denominator() - 1) / scaled.denominator();
    if (time < ExactSeconds{} || frames > std::numeric_limits<std::int64_t>::max())
        throw BindingError(Kind::invalid, path, where, "sample boundary outside the scene timeline");
    return frames.convert_to<std::uint64_t>();
}

struct Selection {
    std::optional<PathOccurrence> content;
    std::vector<PathOccurrence> objects;
    Bounds ancestors;
    std::string path;
    ExactSeconds origin;
    std::optional<ExactSeconds> duration;
    double gain{1.};
};

class Compiler {
    BoundPresentation result;
    const ParsedDocument& doc;
    allocation::Budget budget;
    std::map<std::string, const ChnaEntry*> rows;
    std::map<std::string, std::vector<const SourceProperty*>> properties;
    // libadm synchronizes AT/AS backlinks. Preserve authored claims to detect
    // contradictions that synchronization can otherwise replace.
    std::map<std::string, std::vector<std::pair<std::string, XmlLocation>>> stream_claims;
    std::map<std::string, allocation::Pack> expanded;
    std::map<std::string, std::size_t> channels;
    using Edges = std::vector<PathOccurrence>;
    std::map<std::string, std::map<std::string_view, Edges>> selected_edges;
    std::set<std::string> ignored;
    struct ActiveAvs {
        std::string referrer;
        SourceRef reference;
    };
    std::map<std::string, std::vector<ActiveAvs>> alternatives;

    XmlLocation origin(const std::string& id) const {
        auto it = doc.elements.find(id);
        return it == doc.elements.end() ? XmlLocation{} : it->second.where;
    }
    void charge(const std::string& path, XmlLocation where, std::size_t n = 1) {
        budget.charge(path, where, n);
    }

    const Edges& edges(const std::string& id, std::string_view field) {
        auto [entry, fresh] = selected_edges.try_emplace(id);
        if (fresh) {
            const auto& e = doc.elements.at(id);
            charge(id, e.where, e.references.size());
            for (const auto& r : e.references)
                entry->second[r.field].push_back({r.id, 0, r.where});
            for (auto& [name, refs] : entry->second) {
                std::stable_sort(refs.begin(), refs.end(),
                                 [](const auto& a, const auto& b) { return a.id < b.id; });
                for (std::size_t i = 1; i < refs.size(); ++i)
                    if (refs[i - 1].id == refs[i].id)
                        refs[i].occurrence = refs[i - 1].occurrence + 1;
            }
        }
        return entry->second[field];
    }

    void preflight(const std::string& id, const std::string& path) {
        const auto it = properties.find(id);
        if (it == properties.end())
            return;
        bool object = id.starts_with("AO_");
        std::set<std::string> gain_bounds;
        struct PositionLimit {
            std::string axis, bound;
        };
        std::map<const SourceProperty*, PositionLimit> position_limits;
        for (const auto* field : it->second) {
            const auto& p = *field;
            charge(path, p.where);
            const auto& name = p.local_name;
            const SourceProperty* parent = p.parent_property ? &doc.properties[*p.parent_property] : nullptr;
            const auto* root = field;
            while (root->parent_property)
                root = &doc.properties[*root->parent_property];
            // The reference screen describes the mastering display. Every selected
            // block requesting screen-relative processing is gated by the timeline.
            if (id.starts_with("APR_") && p.path == "audioProgramme" && !root->attribute &&
                (root->local_name == "audioProgrammeReferenceScreen" ||
                 root->local_name == "authoringInformation"))
                continue;
            if (p.attribute && !parent) {
                if (object && p.path == "audioObject") {
                    if (name == "interact" || name == "dialogue" ||
                        (name == "importance" && xml_number(p.value) == 10) ||
                        (name == "disableDucking" && xml_number(p.value) == 0))
                        continue;
                }
                if (id.starts_with("AP_") && p.path == "audioPackFormat" && name == "importance" &&
                    xml_number(p.value) == 10)
                    continue;
                if (id.starts_with("APR_") && p.path == "audioProgramme" && name == "maxDuckingDepth" &&
                    xml_number(p.value) == 0)
                    continue;
            }
            if (id.starts_with("AP_") && p.path == "audioPackFormat" && !parent &&
                name == "absoluteDistance" && xml_number(p.value).value_or(0) < 0)
                continue;
            if (object && p.path == "audioObject" && !root->attribute) {
                if (root->local_name == "positionOffset") {
                    if (field == root && xml_number(p.value) == 0)
                        continue;
                    if (parent == root && p.attribute && name == "coordinate" &&
                        (p.value == "X" || p.value == "Y" || p.value == "Z" || p.value == "azimuth" ||
                         p.value == "elevation" || p.value == "distance"))
                        continue;
                }
                if (field == root && name == "headLocked" && xml_number(p.value) == 0)
                    continue;
                if (root->local_name == "audioObjectInteraction") {
                    if (field == root ||
                        (parent == root && p.attribute &&
                         (name == "onOffInteract" || name == "gainInteract" || name == "positionInteract")))
                        continue;
                    if (parent == root && !p.attribute && name == "gainInteractionRange")
                        continue;
                    if (parent == root && !p.attribute && name == "positionInteractionRange") {
                        position_limits.try_emplace(field);
                        continue;
                    }
                    if (parent && position_limits.contains(parent) && p.attribute) {
                        if (name == "bound") {
                            position_limits[parent].bound = p.value;
                            continue;
                        }
                        if (name == "coordinate") {
                            position_limits[parent].axis = p.value;
                            continue;
                        }
                    }
                    if (parent && parent->local_name == "gainInteractionRange" && p.attribute &&
                        parent->parent_property && &doc.properties[*parent->parent_property] == root) {
                        if (name == "gainUnit")
                            continue;
                        if (name == "bound") {
                            if (!gain_bounds.insert(p.value).second)
                                throw BindingError(Kind::invalid, path, p.where,
                                                   "duplicate gain interaction bound");
                            continue;
                        }
                    }
                }
            }
            throw BindingError(Kind::unsupported, path + "." + name, p.where,
                               "unsupported selected ADM property");
        }
        if (!position_limits.empty()) {
            auto ao = doc.definitions->lookup(adm::parseAudioObjectId(id));
            const auto interaction = ao->get<adm::AudioObjectInteraction>();
            bool enabled = ao->has<adm::Interact>() && ao->get<adm::Interact>().get() &&
                           interaction.has<adm::PositionInteract>() &&
                           interaction.get<adm::PositionInteract>().get();
            struct Range {
                std::optional<double> lo, hi;
                XmlLocation where;
            };
            std::map<std::string, Range> ranges;
            for (const auto& [p, coordinate] : position_limits) {
                auto& range = ranges[coordinate.axis];
                auto& bound = coordinate.bound == "min" ? range.lo : range.hi;
                auto value = xml_number(p->value);
                if (bound || !value)
                    throw BindingError(Kind::invalid, path + ".positionInteractionRange", p->where,
                                       "duplicate or invalid coordinate bound");
                bound = *value;
                range.where = p->where;
            }
            for (const auto& [axis, range] : ranges) {
                // BS.2076 section 13 enables bounded interaction per axis only
                // when both limits exist. The admitted initial offset is zero.
                if (!range.lo || !range.hi)
                    continue;
                if (*range.lo > *range.hi)
                    throw BindingError(Kind::invalid, path + ".positionInteractionRange", range.where,
                                       "reversed bounds on " + axis);
                if (enabled && (*range.lo > 0 || *range.hi < 0))
                    throw BindingError(Kind::unsupported, path + ".positionInteractionRange", range.where,
                                       "initial position offset changes on " + axis);
            }
        }
    }

    // An object's own linear gain after its initial interaction clamp; 0 when muted.
    double object_gain(const std::string& id, const std::string& path) {
        const auto obj = doc.definitions->lookup(adm::parseAudioObjectId(id));
        double gain = obj->get<adm::Gain>().asLinear();
        if (obj->has<adm::AudioObjectInteraction>()) {
            const bool enabled = obj->has<adm::Interact>() && obj->get<adm::Interact>().get();
            if (!enabled && doc.explicit_version.value_or(0) >= 3)
                throw BindingError(Kind::invalid, path + ".audioObjectInteraction", origin(id),
                                   "interaction requires interact=1");
            auto interaction = obj->get<adm::AudioObjectInteraction>();
            if (enabled && interaction.has<adm::GainInteract>() &&
                interaction.get<adm::GainInteract>().get() && interaction.has<adm::GainInteractionRange>()) {
                auto range = interaction.get<adm::GainInteractionRange>();
                double lo = 0, hi = std::numeric_limits<double>::infinity();
                if (range.has<adm::GainInteractionMin>())
                    lo = range.get<adm::GainInteractionMin>().get().asLinear();
                if (range.has<adm::GainInteractionMax>())
                    hi = range.get<adm::GainInteractionMax>().get().asLinear();
                if (lo < 0 || !std::isfinite(lo) || hi < lo ||
                    (range.has<adm::GainInteractionMax>() && !std::isfinite(hi)))
                    throw BindingError(Kind::invalid, path + ".gainInteractionRange", origin(id),
                                       "invalid gain bounds");
                gain = std::clamp(gain, lo, hi);
            }
        }
        if (!std::isfinite(gain))
            throw BindingError(Kind::invalid, path + ".gain", origin(id),
                               "unrepresentable effective linear gain");
        if (gain < 0)
            throw BindingError(Kind::unsupported, path + ".gain", origin(id),
                               "negative effective gain outside the scene profile");
        return obj->get<adm::Mute>().get() ? 0. : gain;
    }

    // libadm keeps no screen values, so the reference screen comes from the
    // programme's recorded source properties: aspectRatio, then one
    // screenCentrePosition and one screenWidth, both polar (azimuth and
    // elevation, distance defaulting to 1; width azimuth) or both Cartesian
    // (X, Y and Z; width X).
    std::optional<AdmScreen> reference_screen(const std::string& programme) {
        const auto found = properties.find(programme);
        if (found == properties.end())
            return std::nullopt;
        const auto path = programme + ".audioProgrammeReferenceScreen";
        // Document parsing admits at most one.
        const auto at = std::find_if(found->second.begin(), found->second.end(), [](const SourceProperty* p) {
            return p->path == "audioProgramme" && !p->attribute && !p->parent_property &&
                   p->local_name == "audioProgrammeReferenceScreen";
        });
        if (at == found->second.end())
            return std::nullopt;
        const auto* root = *at;
        const auto index = static_cast<std::size_t>(root - doc.properties.data());
        const auto child_of = [&](const SourceProperty& p, std::size_t parent) {
            return p.parent_property && *p.parent_property == parent;
        };
        std::optional<double> aspect;
        std::map<std::string, std::map<std::string, double>> parts;
        for (const auto* p : found->second) {
            if (!child_of(*p, index))
                continue;
            const auto value = xml_number(p->value);
            if (p->attribute && p->local_name == "aspectRatio" && value) {
                aspect = value;
                continue;
            }
            if (p->attribute || (p->local_name != "screenCentrePosition" && p->local_name != "screenWidth"))
                throw BindingError(Kind::invalid, path + "." + p->local_name, p->where,
                                   "unexpected or non-numeric reference screen field");
            if (!parts.try_emplace(p->local_name).second)
                throw BindingError(Kind::invalid, path + "." + p->local_name, p->where,
                                   "duplicate reference screen element");
            const auto part = static_cast<std::size_t>(p - doc.properties.data());
            for (const auto* a : found->second) {
                if (!child_of(*a, part))
                    continue;
                const auto number = xml_number(a->value);
                if (!a->attribute || !number)
                    throw BindingError(Kind::invalid, path + "." + p->local_name, a->where,
                                       "reference screen coordinates are numeric attributes");
                parts[p->local_name][a->local_name] = *number;
            }
        }
        const auto& centre = parts["screenCentrePosition"];
        const auto& width = parts["screenWidth"];
        // Exactly the required attributes and any of the optional ones.
        const auto keys = [](const std::map<std::string, double>& m, std::initializer_list<const char*> required,
                             std::initializer_list<const char*> optional) {
            std::size_t known = 0;
            for (const auto* k : required) {
                if (!m.contains(k))
                    return false;
                ++known;
            }
            for (const auto* k : optional)
                known += m.contains(k);
            return known == m.size();
        };
        std::optional<AdmScreen> screen;
        if (aspect && keys(centre, {"azimuth", "elevation"}, {"distance"}) && keys(width, {"azimuth"}, {}))
            screen = AdmPolarScreen{*aspect, centre.at("azimuth"), centre.at("elevation"),
                                    centre.contains("distance") ? centre.at("distance") : 1.0, width.at("azimuth")};
        else if (aspect && keys(centre, {"X", "Y", "Z"}, {}) && keys(width, {"X"}, {}))
            screen = AdmCartesianScreen{*aspect, centre.at("X"), centre.at("Y"), centre.at("Z"), width.at("X")};
        else
            throw BindingError(Kind::invalid, path, root->where,
                               "a reference screen needs aspectRatio and a polar or a Cartesian centre and width");
        if (!detail::adm_screen_valid(*screen))
            throw BindingError(Kind::invalid, path, root->where,
                               "reference screen outside the BS.2076 ranges or without edges");
        return screen;
    }

    allocation::Input resolve(const PathOccurrence& ref, const std::string& context) {
        const std::string path = context + "/" + ref.id;
        const auto row = rows.find(ref.id);
        if (row == rows.end())
            throw BindingError(Kind::invalid, path, ref.where, "selected UID has no CHNA physical track");
        const auto& track = *row->second;
        const XmlLocation where{0, 0, 0, track.row};
        if (track.track_ref == unassigned_track_format)
            throw BindingError(Kind::invalid, path, where, "selected UID names an unassigned CHNA track");
        if (!track.track_index || track.track_index > result.source.channels)
            throw BindingError(Kind::invalid, path, where, "physical track outside PCM channels");
        auto uid = doc.definitions->lookup(adm::parseAudioTrackUidId(ref.id));
        if ((uid->has<adm::SampleRate>() && uid->get<adm::SampleRate>().get() != result.source.sample_rate) ||
            (uid->has<adm::BitDepth>() && uid->get<adm::BitDepth>().get() != result.source.bits_per_sample &&
             uid->get<adm::BitDepth>().get() != result.source.signal_bits()))
            throw BindingError(Kind::invalid, path, where, "UID sample rate or bit depth differs from PCM");
        preflight(ref.id, path);
        const auto pack = uid->getReference<adm::AudioPackFormat>();
        if (!pack)
            throw BindingError(Kind::unsupported, path, where, "UID without an audioPackFormat binding");
        auto channel = uid->getReference<adm::AudioChannelFormat>();
        if (channel && !doc.axml.empty() && doc.explicit_version.value_or(0) < 2)
            throw BindingError(Kind::invalid, path, edges(ref.id, "audioChannelFormatIDRef").front().where,
                               "direct audioChannelFormatIDRef requires BS.2076-2 or newer in AXML");
        if (auto format = uid->getReference<adm::AudioTrackFormat>()) {
            const auto stream = format->getReference<adm::AudioStreamFormat>();
            if (!stream)
                throw BindingError(Kind::invalid, path, where, "track format lacks a stream");
            const auto at = id_of(format), as = id_of(stream);
            if (auto claims = stream_claims.find(at); claims != stream_claims.end())
                for (const auto& [expected, claim_origin] : claims->second)
                    if (expected != as)
                        throw BindingError(Kind::invalid, path + "/" + at, claim_origin,
                                           "inconsistent stream reference " + expected + " vs " + as);
            preflight(at, path + "/" + at);
            preflight(as, path + "/" + at + "/" + as);
            if (format->get<adm::FormatDescriptor>() != adm::FormatDefinition::PCM ||
                stream->get<adm::FormatDescriptor>() != adm::FormatDefinition::PCM)
                throw BindingError(Kind::unsupported, path + "/" + at + "/" + as, where,
                                   "track and stream must describe PCM");
            const auto track_id = format->get<adm::AudioTrackFormatId>();
            const auto stream_id = stream->get<adm::AudioStreamFormatId>();
            if (track_id.get<adm::TypeDescriptor>() != stream_id.get<adm::TypeDescriptor>() ||
                track_id.get<adm::AudioTrackFormatIdValue>().get() !=
                    stream_id.get<adm::AudioStreamFormatIdValue>().get())
                throw BindingError(Kind::invalid, path + "/" + at + "/" + as, origin(at),
                                   "encoded track ID disagrees with its stream ID");
            if (track_id.get<adm::AudioTrackFormatIdCounter>().get() != 1 ||
                stream->getAudioTrackFormatReferences().size() != 1)
                throw BindingError(Kind::invalid, path + "/" + at + "/" + as, origin(at),
                                   "PCM stream requires a single track format with counter 01");
            channel = stream->getReference<adm::AudioChannelFormat>();
            if (stream->getReference<adm::AudioPackFormat>())
                throw BindingError(Kind::unsupported, path + "/" + as, where, "pack-based stream");
        }
        if (!channel)
            throw BindingError(Kind::invalid, path, where, "UID has no resolved channel");
        return {ref.id, id_of(channel), id_of(pack)};
    }

    const allocation::Pack& expand(const std::string& root, const std::string& context) {
        auto [entry, inserted] = expanded.try_emplace(root);
        if (!inserted)
            return entry->second;
        std::map<std::string, std::pair<std::string, XmlLocation>> visited;
        std::vector<std::string> chain;
        const auto walk = [&](auto&& self, const std::string& id, const std::string& path,
                              XmlLocation where) -> void {
            charge(path, where);
            if (auto [it, new_id] = visited.emplace(id, std::pair{path, where}); !new_id)
                throw BindingError(Kind::invalid, path, where,
                                   "duplicate pack/channel route; first at " + it->second.first +
                                       " (XML byte " + std::to_string(it->second.second.byte) + ")");
            if (id.substr(3, 4) != root.substr(3, 4))
                throw BindingError(Kind::invalid, path, where, "inconsistent pack/channel type ancestry");
            if (id.starts_with("AC_")) {
                charge(path, where, chain.size());
                entry->second.push_back({chain, id});
                return;
            }
            chain.push_back(id);
            if (auto it = doc.elements.find(id); it != doc.elements.end()) {
                // ADM lists each pack's own channels first, then its ordered child packs.
                for (auto field : {"audioChannelFormatIDRef", "audioPackFormatIDRef"})
                    for (const auto& r : it->second.references)
                        if (r.field == field)
                            self(self, r.id, path + "/" + r.id, r.where);
            } else {
                auto pack = doc.definitions->lookup(adm::parseAudioPackFormatId(id));
                for (const auto& c : pack->getReferences<adm::AudioChannelFormat>()) {
                    auto child = id_of(c);
                    self(self, child, path + "/" + child, where);
                }
                for (const auto& p : pack->getReferences<adm::AudioPackFormat>()) {
                    auto child = id_of(p);
                    self(self, child, path + "/" + child, where);
                }
            }
            chain.pop_back();
        };
        walk(walk, root, context + "/" + root, origin(root));
        return entry->second;
    }

    std::set<std::string> possible_roots(const std::vector<allocation::Input>& inputs,
                                         const std::string& path) {
        std::map<std::string, std::vector<std::string>> parents;
        for (const auto& pack : doc.definitions->getElements<adm::AudioPackFormat>()) {
            for (const auto& child : pack->getReferences<adm::AudioPackFormat>()) {
                charge(path, {});
                parents[id_of(child)].push_back(id_of(pack));
            }
        }
        std::set<std::string> candidates;
        std::vector<std::string> pending;
        for (const auto& input : inputs)
            if (candidates.insert(input.pack).second)
                pending.push_back(input.pack);
        while (!pending.empty()) {
            auto id = std::move(pending.back());
            pending.pop_back();
            for (const auto& p : parents[id])
                if (candidates.insert(p).second)
                    pending.push_back(p);
        }
        return candidates;
    }

    void allocate(const Selection& selected, const std::vector<PathOccurrence>& packs,
                  const std::vector<PathOccurrence>& uids, bool fixed) {
        auto where = selected.objects.empty() ? XmlLocation{} : origin(selected.objects.back().id);
        const auto& path = selected.path;
        charge(path, where, packs.size() + uids.size());
        std::vector<allocation::Input> inputs;
        std::size_t silence = 0;
        for (const auto& uid : uids) {
            if (uid.id == silence_uid)
                ++silence;
            else
                inputs.push_back(resolve(uid, path));
        }
        std::map<std::string, std::size_t> counts;
        for (const auto& pack : packs)
            ++counts[pack.id];
        if (!fixed)
            for (const auto& candidate : possible_roots(inputs, path))
                counts.emplace(candidate, 0);
        std::vector<allocation::Root> roots;
        for (const auto& [root, count] : counts) {
            if (!root.starts_with("AP_0001") && !root.starts_with("AP_0003"))
                throw BindingError(Kind::unsupported, path + "/" + root, origin(root),
                                   "unsupported audio pack type");
            roots.push_back({root, &expand(root, path), fixed ? std::optional(count) : std::nullopt});
        }
        auto assignment = allocation::solve(roots, inputs, silence, budget, path, where);
        std::map<std::string, std::size_t> instance_numbers;
        std::set<std::string> checked_packs;
        for (const auto& instance : assignment) {
            const auto& root = roots[instance.root];
            auto instance_number = instance_numbers[root.id]++;
            for (std::size_t s = 0; s < instance.labels.size(); ++s) {
                const auto& slot = (*root.slots)[s];
                auto pack_path = path;
                for (const auto& p : slot.packs) {
                    pack_path += "/" + p;
                    if (checked_packs.insert(p).second)
                        preflight(p, pack_path);
                }
                auto [channel, new_channel] = channels.emplace(slot.channel, result.channels.size());
                if (new_channel)
                    result.channels.push_back(
                        {slot.channel,
                         doc.definitions->lookup(adm::parseAudioChannelFormatId(slot.channel))});
                charge(path, where, selected.objects.size() + selected.ancestors.size() + slot.packs.size());
                BoundItem item;
                item.element = ElementId(result.items.size() + 1);
                item.content = selected.content;
                item.objects = selected.objects;
                item.ancestors = selected.ancestors;
                item.start = selected.origin;
                item.duration = selected.duration;
                item.gain = selected.gain;
                item.pack_path = slot.packs;
                item.channel_index = channel->second;
                item.pack_instance = instance_number;
                item.slot = s;
                if (slot.channel.starts_with("AC_0001") && !doc.elements.contains(slot.packs.back()))
                    item.common_pack_id = slot.packs.back();
                if (auto label = instance.labels[s]) {
                    item.uid = inputs[label - 1].uid;
                    item.track = *rows.at(*item.uid);
                    item.signal = SignalId(item.track->track_index);
                } else
                    item.signal = SignalId(std::numeric_limits<std::uint64_t>::max());
                result.items.push_back(std::move(item));
            }
        }
    }

    void complementary() {
        std::set<std::string> roots;
        for (const auto& [id, element] : doc.elements) {
            for (const auto& ref : element.references) {
                if (ref.field == "audioComplementaryObjectIDRef") {
                    roots.insert(id);
                    ignored.insert(ref.id);
                }
            }
        }
        for (const auto& root : roots) {
            if (ignored.contains(root))
                throw BindingError(Kind::invalid, root, origin(root),
                                   "multiple default choices in a complementary group");
        }
    }

    // Constituent membership includes ordinary descendants behind a pruned
    // complementary branch. Such a member is a valid but inactive AVS target.
    std::set<std::string> constituents(const std::string& content, bool prune) {
        std::set<std::string> seen;
        std::vector<std::string> pending;
        const auto enqueue = [&](const std::string& id) {
            const auto& refs = edges(id, "audioObjectIDRef");
            charge(id, origin(id), refs.size());
            for (const auto& r : refs)
                if ((!prune || !ignored.contains(r.id)) && seen.insert(r.id).second)
                    pending.push_back(r.id);
        };
        enqueue(content);
        while (!pending.empty()) {
            auto id = std::move(pending.back());
            pending.pop_back();
            charge(id, origin(id));
            enqueue(id);
        }
        return seen;
    }

    void select_alternatives(const std::string& programme, const std::vector<PathOccurrence>& contents) {
        std::set<std::string> owners{programme};
        for (const auto& c : contents)
            owners.insert(c.id);
        std::map<std::string, std::vector<SourceRef>> refs;
        for (const auto& id : owners)
            for (const auto& r : doc.elements.at(id).references)
                if (r.field == "alternativeValueSetIDRef")
                    refs[id].push_back(r);
        if (refs.empty())
            return;

        std::set<std::string> programme_all, programme_selected;
        auto collect = [&](const std::string& id, const auto& all, const auto& selected) {
            for (const auto& ref : refs[id]) {
                // Source projection has checked definition ownership and resolution.
                const auto target = "AO_" + ref.id.substr(4, 4);
                if (!all.contains(target))
                    throw BindingError(Kind::invalid, id + "/" + ref.id, ref.where,
                                       "AVS outside constituent objects");
                if (selected.contains(target))
                    alternatives[target].push_back({id, ref});
            }
        };
        for (const auto& id : owners) {
            if (id == programme || (!refs.contains(id) && !refs.contains(programme)))
                continue;
            auto all = constituents(id, false);
            auto selected = constituents(id, true);
            if (refs.contains(id))
                collect(id, all, selected);
            programme_all.insert(all.begin(), all.end());
            programme_selected.insert(selected.begin(), selected.end());
        }
        collect(programme, programme_all, programme_selected);
        for (const auto& [target, active] : alternatives)
            if (active.size() > 1)
                throw BindingError(Kind::invalid, active.back().referrer + "/" + target,
                                   active.back().reference.where,
                                   "multiple active AVS references including " + active.front().reference.id +
                                       " and " + active.back().reference.id);
    }

    void visit(const Selection& parent, const PathOccurrence& edge) {
        charge(edge.id, edge.where);
        if (ignored.contains(edge.id))
            return;
        Selection selected = parent;
        selected.objects.push_back(edge);
        selected.path = parent.path.empty() ? edge.id : parent.path + "/" + edge.id;
        const auto& path = selected.path;
        charge(path, edge.where, selected.objects.size());
        const auto& e = doc.elements.at(edge.id);
        preflight(edge.id, path);
        if (const auto active = alternatives.find(edge.id); active != alternatives.end()) {
            const auto& a = active->second.front();
            if (a.referrer == result.programme || (selected.content && a.referrer == selected.content->id))
                throw BindingError(Kind::unsupported, path + "/" + a.reference.id, a.reference.where,
                                   "active alternative value set");
        }
        selected.origin = e.start ? e.start->seconds : ExactSeconds{};
        selected.duration = e.duration ? std::optional(e.duration->seconds) : std::nullopt;
        frames_ceil(selected.origin, result.source.sample_rate, path, e.where);
        if (selected.duration)
            frames_ceil(selected.origin + *selected.duration, result.source.sample_rate, path,
                        e.duration->where);
        if (!parent.objects.empty() && selected.origin < parent.origin)
            throw BindingError(Kind::invalid, path, e.where, "object starts before its parent");
        if (parent.duration)
            selected.ancestors.push_back(
                {parent.objects.back().id, parent.origin, parent.origin + *parent.duration});
        if (!selected.ancestors.empty()) {
            const auto& bound = selected.ancestors.back();
            if (selected.origin > bound.end ||
                (selected.duration && selected.origin + *selected.duration > bound.end))
                throw BindingError(Kind::invalid, path, e.where,
                                   "object exceeds explicit ancestor " + bound.id);
            if (!selected.duration && !result.implicit_containment) {
                const auto programme_length = result.declared_duration.value_or(
                    ExactSeconds(result.source.frame_count, result.source.sample_rate));
                if (selected.origin + programme_length > bound.end)
                    result.implicit_containment.emplace(
                        Kind::unsupported, path, e.where,
                        "unspecified object duration exceeds explicit ancestor " + bound.id +
                            " under programme-duration default");
            }
        }
        const auto& children = edges(edge.id, "audioObjectIDRef");
        // Gains multiply along the actual path, so an object shared by two
        // parents takes each parent's gain once on its own path; a mute anywhere
        // on the path silences it.
        selected.gain = parent.gain * object_gain(edge.id, path);
        if (!std::isfinite(selected.gain))
            throw BindingError(Kind::unsupported, path + ".gain", origin(edge.id),
                               "effective gain along the object path exceeds double");
        const auto& packs = edges(edge.id, "audioPackFormatIDRef");
        const auto& uids = edges(edge.id, "audioTrackUIDRef");
        if (!packs.empty() || !uids.empty())
            allocate(selected, packs, uids, true);
        for (const auto& child : children)
            visit(selected, child);
    }

  public:
    Compiler(std::shared_ptr<const ParsedDocument> source, PcmFormat pcm, BindingLimits limits)
        : result{std::move(source), pcm}, doc(*result.document), budget{limits.max_work} {
        for (const auto& [id, e] : doc.elements) {
            if (!id.starts_with("AT_") && !id.starts_with("AS_"))
                continue;
            for (const auto& r : e.references) {
                if (r.field == "audioStreamFormatIDRef")
                    stream_claims[id].emplace_back(r.id, r.where);
                else if (r.field == "audioTrackFormatIDRef")
                    stream_claims[r.id].emplace_back(id, r.where);
            }
        }
        for (const auto& row : doc.chna)
            rows.emplace(adm::formatId(adm::parseAudioTrackUidId(row.uid)), &row);
        for (const auto& p : doc.properties)
            if (p.kind == PropertyKind::processing && p.alternative_id.empty() && !p.block_index &&
                !p.owner_id.starts_with("AC_"))
                properties[p.owner_id].push_back(&p);
    }

    BoundPresentation run(std::optional<std::string> requested) {
        preflight({}, "audioFormatExtended");
        if (!result.source.sample_rate)
            throw BindingError(Kind::invalid, "PCM", {}, "zero sample rate");
        result.readable_frames = result.source.frame_count;
        auto first = doc.elements.lower_bound("APR_");
        if (requested) {
            try {
                result.programme = adm::formatId(adm::parseAudioProgrammeId(*requested));
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception&) {
                throw BindingError(Kind::missing_programme, *requested, {}, "unknown requested programme");
            }
            if (!doc.elements.contains(*result.programme))
                throw BindingError(Kind::missing_programme, *requested, {}, "unknown requested programme");
        } else if (first != doc.elements.end() && first->first.starts_with("APR_"))
            result.programme = first->first;
        complementary();
        if (result.programme) {
            const auto& id = *result.programme;
            const auto& p = doc.elements.at(id);
            preflight(id, id);
            if (p.end) {
                result.declared_duration = p.end->seconds - (p.start ? p.start->seconds : ExactSeconds{});
                result.declared_frames =
                    frames_ceil(*result.declared_duration, result.source.sample_rate, id, p.end->where);
                result.readable_frames = std::min(*result.declared_frames, result.source.frame_count);
            }
            result.reference_screen = reference_screen(id);
            const auto& contents = edges(id, "audioContentIDRef");
            select_alternatives(id, contents);
            for (const auto& content : contents) {
                charge(content.id, content.where);
                Selection s;
                s.content = content;
                s.path = id + "/" + content.id;
                preflight(content.id, s.path);
                for (const auto& root : edges(content.id, "audioObjectIDRef"))
                    visit(s, root);
            }
        } else {
            std::set<std::string> children;
            std::vector<PathOccurrence> objects;
            for (const auto& [id, e] : doc.elements) {
                if (!id.starts_with("AO_"))
                    continue;
                objects.push_back({id, 0, e.where});
                for (const auto& r : e.references)
                    if (r.field == "audioObjectIDRef")
                        children.insert(r.id);
            }
            if (objects.empty()) {
                Selection s;
                s.path = "CHNA";
                std::vector<PathOccurrence> tracks;
                for (const auto& [id, row] : rows)
                    if (row->track_ref != unassigned_track_format)
                        tracks.push_back({id, 0, {0, 0, 0, row->row}});
                if (!tracks.empty())
                    allocate(s, {}, tracks, false);
            } else
                for (const auto& object : objects)
                    if (!children.contains(object.id))
                        visit({}, object);
        }
        if (result.readable_frames > std::numeric_limits<std::int64_t>::max())
            throw BindingError(Kind::invalid, "PCM", {}, "readable frames outside the scene timeline");
        result.work = budget.used;
        return std::move(result);
    }
};
} // namespace

BoundPresentation compile_presentation(std::shared_ptr<const ParsedDocument> document, const PcmFormat& pcm,
                                       std::optional<std::string> programme, const BindingLimits& limits) {
    return Compiler(std::move(document), pcm, limits).run(std::move(programme));
}
} // namespace ooa::adm_detail
