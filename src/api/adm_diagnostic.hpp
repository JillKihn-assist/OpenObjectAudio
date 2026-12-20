// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/adm_reader.hpp>
#include <ooa/ooa.h>

#include <algorithm>
#include <cstring>
#include <string_view>

namespace ooa::adm_detail {

inline ooa_status diagnostic_status(AdmErrorKind kind) noexcept {
    using enum AdmErrorKind;
    switch (kind) {
    case invalid_argument: return OOA_INVALID_ARGUMENT;
    case io: return OOA_IO_ERROR;
    case invalid_data: return OOA_CORRUPT;
    case unsupported: return OOA_UNSUPPORTED;
    case resource_limit: return OOA_LIMIT_EXCEEDED;
    case missing_programme:
    case missing_transport: return OOA_NOT_FOUND;
    case ambiguous_binding:
    case unmapped_track: return OOA_BINDING_UNRESOLVED;
    }
    return OOA_DEPENDENCY_ERROR;
}

inline std::uint32_t diagnostic_stage(AdmStage stage) noexcept {
    using enum AdmStage;
    switch (stage) {
    case container: return OOA_ADM_STAGE_CONTAINER;
    case xml: return OOA_ADM_STAGE_XML;
    case binding: return OOA_ADM_STAGE_BINDING;
    case timeline: return OOA_ADM_STAGE_TIMELINE;
    case reader: return OOA_ADM_STAGE_READER;
    }
    return OOA_ADM_STAGE_READER;
}

inline void copy_diagnostic(ooa_adm_diagnostic& target, const AdmDiagnostic& detail,
                            std::optional<std::uint64_t> failed_offset = {}, bool include_transport = false) noexcept {
    const auto offset = failed_offset ? failed_offset : detail.byte_offset;
    target.status = failed_offset ? OOA_IO_ERROR : diagnostic_status(detail.kind);
    target.stage = diagnostic_stage(detail.stage);
    target.byte_known = offset.has_value();
    target.byte_offset = offset.value_or(0);
    target.xml_line_known = detail.xml_line.has_value();
    target.xml_line = detail.xml_line.value_or(0);
    target.xml_column_known = detail.xml_column.has_value();
    target.xml_column = detail.xml_column.value_or(0);
    target.chna_row_known = detail.chna_row.has_value();
    target.chna_row = detail.chna_row.value_or(0);
    target.message_bytes = 0;
    std::size_t written{};
    const auto append = [&](std::string_view part) noexcept {
        target.message_bytes += part.size();
        const auto bytes = std::min(part.size(), sizeof(target.message) - 1 - written);
        if (bytes) std::memcpy(target.message + written, part.data(), bytes);
        written += bytes;
    };
    if (include_transport && detail.source && !detail.source->empty()) {
        append(*detail.source);
        append(": ");
    }
    append(detail.message);
    target.message[written] = 0;
}

} // namespace ooa::adm_detail
