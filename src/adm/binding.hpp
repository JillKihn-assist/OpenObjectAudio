// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "document.hpp"
#include "ooa/scene_frame.hpp"

namespace adm {
class AudioChannelFormat;
}

namespace ooa::adm_detail {

// A finite xs:double-like value with optional surrounding whitespace, or nothing.
std::optional<double> xml_number(std::string_view value);

enum class BindingErrorKind {
    missing_programme,
    invalid,
    contradictory,
    ambiguous,
    unsupported,
    resource_limit
};

struct BindingError : std::runtime_error {
    BindingError(BindingErrorKind cause, std::string path, XmlLocation where, std::string detail);
    BindingErrorKind kind;
    std::string path;
    XmlLocation where;
};

// The work limit accounts for graph visits, expanded slots, indexed candidates
// and search transitions over the entire presentation, including repeated paths.
struct BindingLimits {
    std::size_t max_work;
};

struct PathOccurrence {
    std::string id;
    std::size_t occurrence{}; // Zero-based among references to the same ID from this parent.
    XmlLocation where;        // Origin of this reference (definition for a selected root).
};

struct ObjectBound {
    std::string id;
    ExactSeconds start, end;
};

struct BoundChannel {
    std::string id;
    std::shared_ptr<const adm::AudioChannelFormat> definition;
    // Timeline consumes all processing properties owned by this channel
    // (including its block-indexed properties) and its SourceElement.blocks.
};

struct BoundItem {
    ElementId element{};
    SignalId signal{};
    std::optional<PathOccurrence> content;
    std::vector<PathOccurrence> objects;
    std::vector<std::string> pack_path; // Root through immediate containing pack.
    std::size_t pack_instance{}, slot{}, channel_index{};
    std::optional<std::string> common_pack_id;
    // Absence identifies an explicitly silent slot; its ElementId stays distinct.
    std::optional<std::string> uid;
    std::optional<ChnaEntry> track;
    ExactSeconds start;
    std::optional<ExactSeconds> duration;
    std::vector<ObjectBound> ancestors; // Only authored finite ancestors.
    double gain{1.0};
};

struct BoundPresentation {
    std::shared_ptr<const ParsedDocument> document;
    PcmFormat source;
    std::optional<std::string> programme;
    // The selected programme's audioProgrammeReferenceScreen.
    std::optional<AdmScreen> reference_screen;
    std::optional<ExactSeconds> declared_duration;
    std::optional<std::uint64_t> declared_frames;
    std::uint64_t readable_frames{};
    std::vector<BoundChannel> channels;
    std::vector<BoundItem> items;
    // Timeline validates all authored blocks against explicit bounds first.
    // Then any unresolved implicit nested duration disqualifies the presentation.
    std::optional<BindingError> implicit_containment;
    std::size_t work{};
};

BoundPresentation compile_presentation(std::shared_ptr<const ParsedDocument> document, const PcmFormat& pcm,
                                       std::optional<std::string> programme, const BindingLimits& limits);

} // namespace ooa::adm_detail
