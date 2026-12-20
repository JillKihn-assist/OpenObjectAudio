// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "document.hpp"
#include <rapidxml/rapidxml.hpp>
#include <string_view>
#include <unordered_map>

namespace ooa::adm_detail {

using Node = rapidxml::xml_node<>;
using Attribute = rapidxml::xml_attribute<>;

struct XmlArena {
    XmlArena();
    XmlArena(const XmlArena&) = delete;
    XmlArena& operator=(const XmlArena&) = delete;
    rapidxml::xml_document<> dom;
    Node* root{};
    std::string uri;
    std::unordered_map<const void*, XmlLocation> locations;

    XmlLocation origin(const void* item) const;
    char* copy(std::string_view text);
    Node* add(Node& parent, std::string_view name, XmlLocation where);
    void attribute(Node& node, std::string_view name, std::string_view value, XmlLocation where);
};

// Resolve a typed ADM element or IDRef before merging serial updates.
std::string canonical_adm_id(std::string_view kind, std::string_view value, XmlLocation where);
void read_xml(XmlArena& arena, std::string_view input, const XmlLimits& limits);
SourceTime parse_source_time(std::string_view text, bool short_form, unsigned version,
                             const XmlLimits& limits, XmlLocation where);
// S-ADM frameFormat and local block times follow BS.2125 independently of the ADM version.
ExactSeconds parse_frame_time(std::string_view text, bool allow_short_decimal, const XmlLimits& limits,
                              XmlLocation where);

} // namespace ooa::adm_detail
