// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/adm_reader.hpp"
#include "timeline.hpp"

#include <memory>
#include <set>
#include <span>
#include <vector>

namespace ooa::adm_detail {

// Shared by the file and serial ADM readers.
AdmErrorKind public_kind(XmlErrorKind kind);
AdmErrorKind public_kind(BindingErrorKind kind);
std::vector<AdmProgrammeInfo> programme_infos(const ParsedDocument& document);
std::shared_ptr<AdmMetadata> make_metadata(const CompiledTimeline& timeline, bool report_chna_rows = true);
std::set<SignalId> active_signals(std::span<const SceneElement> elements);

} // namespace ooa::adm_detail
