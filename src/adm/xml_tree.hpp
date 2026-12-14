// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "document.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ooa::adm_detail {

// A namespace-resolved element tree for documents that are not themselves
// audioFormatExtended, such as serial ADM frames. Names are split into a
// namespace URI and a local name; attribute names keep expat's expanded form
// (uri, separator, local) when qualified. Text holds all character data of
// the element, in order.
struct XmlTreeNode {
    std::string uri, local;
    std::vector<std::pair<std::string, std::string>> attributes;
    std::string text;
    std::vector<XmlTreeNode> children;
    XmlLocation where;

    const std::string* attribute(std::string_view name) const noexcept;
};

inline constexpr char xml_name_separator = '\x1f';

// Applies the byte, node, depth and expanded-name budgets of read_xml and
// rejects DTDs. Throws XmlError.
XmlTreeNode read_xml_tree(std::string_view input, const XmlLimits& limits);

} // namespace ooa::adm_detail
