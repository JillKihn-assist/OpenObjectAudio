// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "source.hpp"

#include <boost/multiprecision/cpp_int.hpp>
#include <boost/rational.hpp>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace adm {
class Document;
}

namespace ooa::adm_detail {

struct XmlLimits {
    std::size_t max_input_bytes, max_depth, max_nodes;
    std::size_t max_graph_depth, max_expanded_paths, max_time_digits;
    std::size_t max_expanded_name_bytes;
};

// XML lines start at one; byte offsets, columns and CHNA row indices start at zero.
struct XmlLocation {
    std::size_t byte{}, line{}, column{};
    std::optional<std::uint32_t> chna_row;
};
enum class XmlErrorKind { invalid, unsupported, resource_limit };
struct XmlError : std::runtime_error {
    XmlError(XmlErrorKind kind, XmlLocation where, const std::string& message);
    XmlErrorKind kind;
    XmlLocation where;
};

using ExactSeconds = boost::rational<boost::multiprecision::cpp_int>;
struct SourceTime {
    std::string text;
    ExactSeconds seconds;
    XmlLocation where;
};

struct SourceBlock {
    std::string id;
    XmlLocation where;
    std::optional<SourceTime> rtime, duration, interpolation_length;
    std::vector<std::string> speaker_labels; // authored DirectSpeakers occurrences, in document order
};

struct SourceRef {
    std::string field, id;
    XmlLocation where;
};

struct SourceElement {
    XmlLocation where;
    std::vector<SourceRef> references;
    std::optional<XmlLocation> unassigned_track; // Reserved track-format marker on a UID.
    std::optional<SourceTime> start, end, duration;
    std::vector<SourceBlock> blocks;
};

enum class PropertyKind { processing, descriptive, foreign_extension };
struct SourceProperty {
    std::string owner_id, alternative_id;
    std::optional<std::size_t> block_index;
    std::string path, uri, local_name, value;
    XmlLocation where;
    PropertyKind kind;
    bool attribute{};
    // Nested opaque nodes retain their parent and one copy of each path segment.
    std::optional<std::size_t> parent_property;
};

struct ParsedDocument {
    std::string axml;
    std::optional<unsigned> explicit_version; // absent in AXML denotes BS.2076-0
    std::shared_ptr<const adm::Document> definitions;
    // Keys and reference targets use libadm's canonical hexadecimal spelling.
    std::map<std::string, SourceElement> elements;
    std::vector<SourceProperty> properties;
    std::vector<ChnaEntry> chna;
};

// All time and ordered reference occurrences belong to the source projection.
// The typed graph supplies element lookup and non-timing typed values.
ParsedDocument parse_document(std::string axml, std::span<const ChnaEntry> chna, const XmlLimits& limits);
std::optional<std::string> default_programme_id(const ParsedDocument& document);

} // namespace ooa::adm_detail
