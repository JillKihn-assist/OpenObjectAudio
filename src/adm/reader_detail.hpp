// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/adm_reader.hpp"
#include "timeline.hpp"

#include <memory>
#include <map>
#include <span>
#include <vector>

namespace ooa::adm_detail {

// Shared by the file and serial ADM readers.
AdmErrorKind public_kind(XmlErrorKind kind);
AdmErrorKind public_kind(BindingErrorKind kind);
std::vector<AdmProgrammeInfo> programme_infos(const ParsedDocument& document);
std::shared_ptr<AdmMetadata> make_metadata(const CompiledTimeline& timeline, bool report_chna_rows = true);
// PCM chunks in configured transport order, with one-based global track numbers.
struct PcmBlock {
    const float* samples{};
    std::uint32_t channels{};
    std::uint32_t offset{};
};

using SignalBindings = std::map<SignalId, std::size_t>;
SignalBindings index_bindings(const AdmMetadata& metadata);
void read_planes(SceneFrameData& data, const SignalBindings& bindings, const AdmMetadata& metadata,
                 std::span<const PcmBlock> inputs);

} // namespace ooa::adm_detail
