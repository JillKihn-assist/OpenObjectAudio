// SPDX-License-Identifier: Apache-2.0
#include "xml_arena.hpp"
#include "xml_tree.hpp"

#include <expat.h>
#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>

namespace ooa::adm_detail {

XmlError::XmlError(XmlErrorKind k, XmlLocation w, const std::string& message)
    : std::runtime_error(message), kind(k), where(w) {}

XmlArena::XmlArena() {
    dom.origin_context = this;
    dom.origin_line = [](const void* ctx, const void* item) -> int {
        auto line = static_cast<const XmlArena*>(ctx)->origin(item).line;
        return line && line <= std::numeric_limits<int>::max() ? static_cast<int>(line) : -1;
    };
}

XmlLocation XmlArena::origin(const void* item) const {
    const auto it = locations.find(item);
    return it == locations.end() ? XmlLocation{} : it->second;
}

char* XmlArena::copy(std::string_view value) {
    auto* out = dom.allocate_string(nullptr, value.size() + 1);
    if (!value.empty())
        std::memcpy(out, value.data(), value.size());
    out[value.size()] = 0;
    return out;
}

Node* XmlArena::add(Node& parent, std::string_view name, XmlLocation where) {
    auto* node = dom.allocate_node(rapidxml::node_element, copy(name));
    parent.append_node(node);
    locations.emplace(node, where);
    return node;
}

void XmlArena::attribute(Node& node, std::string_view name, std::string_view value, XmlLocation where) {
    auto* attr = dom.allocate_attribute(copy(name), copy(value));
    node.append_attribute(attr);
    locations.emplace(attr, where);
}

namespace {
constexpr char separator = xml_name_separator;
constexpr std::string_view adm_uri = "urn:metadata-schema:adm";

struct QName {
    std::string_view uri, local;
};
QName split_name(std::string_view expanded) {
    const auto i = expanded.find(separator);
    if (i == expanded.npos)
        return {{}, expanded};
    return {expanded.substr(0, i), expanded.substr(i + 1)};
}

bool ebu_uri(std::string_view uri) {
    constexpr std::string_view base = "urn:ebu:metadata-schema:ebuCore";
    if (!uri.starts_with(base))
        return false;
    const auto suffix = uri.substr(base.size());
    return suffix.empty() || suffix == "_2014" || suffix == "_2015" || suffix == "_2016" || suffix == "_2017";
}

enum class Stage { outside, ebu, itu, metadata, format, afe, element, foreign };
struct Frame {
    Stage stage;
    Node* node{};
    std::string text;
};

struct Frontend {
    XmlArena& arena;
    const XmlLimits& limits;
    XML_Parser parser;
    std::exception_ptr error;
    std::vector<Frame> stack;
    std::string wrapper_uri;
    std::size_t nodes{}, expanded_name_bytes{};

    void account_name(std::string_view name, XmlLocation where) {
        if (name.size() > limits.max_expanded_name_bytes - expanded_name_bytes)
            throw XmlError(XmlErrorKind::resource_limit, where, "XML expanded-name byte budget");
        expanded_name_bytes += name.size();
    }

    XmlLocation location() const {
        return {static_cast<std::size_t>(XML_GetCurrentByteIndex64(parser)),
                static_cast<std::size_t>(XML_GetCurrentLineNumber64(parser)),
                static_cast<std::size_t>(XML_GetCurrentColumnNumber64(parser)),
                {}};
    }

    template <class Fn> void callback(Fn fn) noexcept {
        if (error)
            return;
        try {
            fn();
        } catch (...) {
            error = std::current_exception();
            XML_StopParser(parser, XML_FALSE);
        }
    }

    Stage stage(QName q) {
        if (stack.empty()) {
            wrapper_uri = q.uri;
            if (q.local == "ituADM" && (q.uri.empty() || q.uri == adm_uri))
                return Stage::itu;
            if (q.local == "ebuCoreMain" && (q.uri.empty() || ebu_uri(q.uri)))
                return Stage::ebu;
            if (q.local == "audioFormatExtended" && (q.uri.empty() || ebu_uri(q.uri) || q.uri == adm_uri))
                return Stage::afe;
            return Stage::outside;
        }
        const auto parent = stack.back().stage;
        if (parent == Stage::afe || parent == Stage::element)
            return q.uri == arena.uri ? Stage::element : Stage::foreign;
        if (q.uri != wrapper_uri)
            return Stage::outside;
        if ((parent == Stage::ebu || parent == Stage::itu) && q.local == "coreMetadata")
            return Stage::metadata;
        if (parent == Stage::metadata && q.local == "format")
            return Stage::format;
        if ((parent == Stage::format || parent == Stage::itu) && q.local == "audioFormatExtended")
            return Stage::afe;
        return Stage::outside;
    }

    void start(const char* expanded, const char** attrs) {
        auto where = location();
        if (nodes == limits.max_nodes || stack.size() == limits.max_depth)
            throw XmlError(XmlErrorKind::resource_limit, where, "XML node or depth budget");
        ++nodes;
        account_name(expanded, where);
        const auto q = split_name(expanded);
        const auto next = stage(q);
        Node* node{};
        if (next == Stage::afe) {
            if (arena.root)
                throw XmlError(XmlErrorKind::invalid, where, "multiple audioFormatExtended elements");
            arena.uri = q.uri;
            arena.root = node = arena.add(arena.dom, q.local, where);
        } else if (next == Stage::element || next == Stage::foreign) {
            if (next == Stage::element && q.local == "audioFormatExtended")
                throw XmlError(XmlErrorKind::invalid, where, "nested audioFormatExtended element");
            // The separator is illegal in XML names and namespace URIs. A foreign
            // empty-namespace reset still needs an explicit marker in the arena.
            if (next == Stage::foreign) {
                auto name = std::string(q.uri) + separator + std::string(q.local);
                node = arena.add(*stack.back().node, name, where);
            } else {
                node = arena.add(*stack.back().node, q.local, where);
            }
        }
        if (node) {
            for (; *attrs; attrs += 2) {
                account_name(attrs[0], where);
                arena.attribute(*node, attrs[0], attrs[1], where);
            }
        }
        stack.push_back({next, node, {}});
    }

    void end() {
        auto& f = stack.back();
        if (f.node && !f.text.empty()) {
            f.node->value(arena.copy(f.text), f.text.size());
        }
        stack.pop_back();
    }
};

template <class Handler> void parse(XML_Parser parser, std::string_view input, Handler& f) {
    do {
        const auto n = std::min<std::size_t>(input.size(), 65536);
        const auto status = XML_Parse(parser, input.data(), static_cast<int>(n), n == input.size());
        if (f.error)
            std::rethrow_exception(f.error);
        if (status == XML_STATUS_ERROR) {
            const auto code = XML_GetErrorCode(parser);
            if (code == XML_ERROR_NO_MEMORY)
                throw std::bad_alloc();
            throw XmlError(XmlErrorKind::invalid, f.location(), XML_ErrorString(code));
        }
        input.remove_prefix(n);
    } while (!input.empty());
}

struct TreeBuilder {
    const XmlLimits& limits;
    XML_Parser parser;
    std::exception_ptr error;
    XmlTreeNode root;
    std::vector<XmlTreeNode*> stack;
    bool started{};
    std::size_t nodes{}, expanded_name_bytes{};

    XmlLocation location() const {
        return {static_cast<std::size_t>(XML_GetCurrentByteIndex64(parser)),
                static_cast<std::size_t>(XML_GetCurrentLineNumber64(parser)),
                static_cast<std::size_t>(XML_GetCurrentColumnNumber64(parser)),
                {}};
    }

    template <class Fn> void callback(Fn fn) noexcept {
        if (error)
            return;
        try {
            fn();
        } catch (...) {
            error = std::current_exception();
            XML_StopParser(parser, XML_FALSE);
        }
    }

    void account_name(std::string_view name, XmlLocation where) {
        if (name.size() > limits.max_expanded_name_bytes - expanded_name_bytes)
            throw XmlError(XmlErrorKind::resource_limit, where, "XML expanded-name byte budget");
        expanded_name_bytes += name.size();
    }

    void start(const char* expanded, const char** attrs) {
        const auto where = location();
        if (nodes == limits.max_nodes || stack.size() == limits.max_depth)
            throw XmlError(XmlErrorKind::resource_limit, where, "XML node or depth budget");
        ++nodes;
        account_name(expanded, where);
        const auto q = split_name(expanded);
        XmlTreeNode* node;
        if (stack.empty()) {
            node = &root;
            started = true;
        } else {
            node = &stack.back()->children.emplace_back();
        }
        node->uri = q.uri;
        node->local = q.local;
        node->where = where;
        for (; *attrs; attrs += 2) {
            account_name(attrs[0], where);
            node->attributes.emplace_back(attrs[0], attrs[1]);
        }
        stack.push_back(node);
    }
};
} // namespace

void read_xml(XmlArena& arena, std::string_view input, const XmlLimits& limits) {
    if (input.size() > limits.max_input_bytes)
        throw XmlError(XmlErrorKind::resource_limit, {}, "AXML byte budget");
    using ParserOwner = std::unique_ptr<XML_ParserStruct, decltype(&XML_ParserFree)>;
    ParserOwner owner(XML_ParserCreateNS(nullptr, separator), XML_ParserFree);
    if (!owner)
        throw std::bad_alloc();
    Frontend f{arena, limits, owner.get()};
    XML_SetUserData(owner.get(), &f);
    XML_SetElementHandler(
        owner.get(),
        [](void* ctx, const char* name, const char** attributes) {
            auto& p = *static_cast<Frontend*>(ctx);
            p.callback([&] { p.start(name, attributes); });
        },
        [](void* ctx, const char*) {
            auto& p = *static_cast<Frontend*>(ctx);
            p.callback([&] { p.end(); });
        });
    XML_SetCharacterDataHandler(owner.get(), [](void* ctx, const char* text, int size) {
        auto& p = *static_cast<Frontend*>(ctx);
        p.callback([&] {
            if (!p.stack.empty() && p.stack.back().node)
                p.stack.back().text.append(text, static_cast<std::size_t>(size));
        });
    });
    XML_SetStartDoctypeDeclHandler(owner.get(), [](void* ctx, const char*, const char*, const char*, int) {
        auto& p = *static_cast<Frontend*>(ctx);
        p.callback(
            [&] { throw XmlError(XmlErrorKind::unsupported, p.location(), "DTD outside ADM XML profile"); });
    });
    parse(owner.get(), input, f);
    if (!arena.root)
        throw XmlError(XmlErrorKind::unsupported, {}, "no audioFormatExtended at a supported wrapper path");
}

const std::string* XmlTreeNode::attribute(std::string_view name) const noexcept {
    for (const auto& [key, value] : attributes)
        if (key == name)
            return &value;
    return nullptr;
}

XmlTreeNode read_xml_tree(std::string_view input, const XmlLimits& limits) {
    if (input.size() > limits.max_input_bytes)
        throw XmlError(XmlErrorKind::resource_limit, {}, "AXML byte budget");
    using ParserOwner = std::unique_ptr<XML_ParserStruct, decltype(&XML_ParserFree)>;
    ParserOwner owner(XML_ParserCreateNS(nullptr, separator), XML_ParserFree);
    if (!owner)
        throw std::bad_alloc();
    TreeBuilder f{limits, owner.get()};
    XML_SetUserData(owner.get(), &f);
    XML_SetElementHandler(
        owner.get(),
        [](void* ctx, const char* name, const char** attributes) {
            auto& p = *static_cast<TreeBuilder*>(ctx);
            p.callback([&] { p.start(name, attributes); });
        },
        [](void* ctx, const char*) {
            auto& p = *static_cast<TreeBuilder*>(ctx);
            p.callback([&] { p.stack.pop_back(); });
        });
    XML_SetCharacterDataHandler(owner.get(), [](void* ctx, const char* text, int size) {
        auto& p = *static_cast<TreeBuilder*>(ctx);
        p.callback([&] {
            if (!p.stack.empty())
                p.stack.back()->text.append(text, static_cast<std::size_t>(size));
        });
    });
    XML_SetStartDoctypeDeclHandler(owner.get(), [](void* ctx, const char*, const char*, const char*, int) {
        auto& p = *static_cast<TreeBuilder*>(ctx);
        p.callback(
            [&] { throw XmlError(XmlErrorKind::unsupported, p.location(), "DTD outside ADM XML profile"); });
    });
    parse(owner.get(), input, f);
    if (!f.started)
        throw XmlError(XmlErrorKind::invalid, {}, "empty XML document");
    return std::move(f.root);
}

} // namespace ooa::adm_detail
