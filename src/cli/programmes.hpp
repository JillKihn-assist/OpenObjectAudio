// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "media.hpp"
#include "../decoder_session_input.hpp"
#include <ooa/ooa.h>
extern "C" {
#include <libavutil/avstring.h>
}
#include <stdexcept>
#include <string_view>

namespace cli {

inline const char *track_metadata(const AVStream &stream, const char *key) {
    const auto *entry = av_dict_get(stream.metadata, key, nullptr, 0);
    if (!entry || !*entry->value) return nullptr;
    const std::string_view text(entry->value);
    auto *next = reinterpret_cast<const uint8_t *>(text.data());
    const auto *end = next + text.size();
    while (next < end) {
        int32_t codepoint{};
        if (av_utf8_decode(&codepoint, &next, end, AV_UTF8_FLAG_ACCEPT_NON_CHARACTERS) < 0)
            return nullptr;
    }
    return entry->value;
}

inline const char *framing_error_name(ooa::Eac3Error error) {
    static constexpr const char *names[] = {"none",
                                            "end_of_input",
                                            "truncated_header",
                                            "invalid_syncword",
                                            "unsupported_bitstream_id",
                                            "reserved_stream_type",
                                            "reserved_sample_rate",
                                            "invalid_frame_size",
                                            "truncated_frame",
                                            "invalid_substream_order",
                                            "inconsistent_substream_configuration",
                                            "invalid_block_count"};
    const auto index = static_cast<size_t>(error);
    return index < std::size(names) ? names[index] : "unknown";
}

// Read just the first complete access unit. MOV supplies it as a single
// packet. Byte streams use the decoder's six-block grouping and lookahead.
template <class Read, class Failure>
ooa::Eac3AccessUnitInfo first_programmes(bool mov, Read read, Failure failure) {
    auto packet = make_packet();
    ooa::Eac3AccessUnitResult inspected;
    if (mov) {
        if (!read(packet.get())) failure(OOA_TRUNCATED, "end_of_input", 0);
        inspected = ooa::inspect_eac3_access_unit({packet->data, static_cast<size_t>(packet->size)});
    } else {
        ooa::session_detail::StreamAssembly assembly;
        std::optional<ooa::session_detail::AccessUnit> ready;
        ooa::DecoderDiagnostic diagnostic;
        const auto check = [&](ooa::DecoderStatus status) {
            using enum ooa::DecoderStatus;
            if (status == ok || status == end) return;
            if (status == limit_exceeded) failure(OOA_LIMIT_EXCEEDED, "limit_exceeded", diagnostic.byte_offset);
            if (status == out_of_memory) failure(OOA_OUT_OF_MEMORY, "out_of_memory", diagnostic.byte_offset);
            const auto code = status == truncated ? OOA_TRUNCATED : status == unsupported ? OOA_UNSUPPORTED : OOA_CORRUPT;
            failure(code, framing_error_name(static_cast<ooa::Eac3Error>(diagnostic.detail)), diagnostic.byte_offset);
        };
        while (!ready && read(packet.get())) {
            auto bytes = std::span<const uint8_t>(packet->data, packet->size);
            while (!bytes.empty() && !ready) {
                const auto pushed = assembly.push({.bytes = bytes}, 0, ready, diagnostic);
                check(pushed.status);
                if (!pushed.consumed_bytes && !ready) throw std::runtime_error("framing made no progress");
                bytes = bytes.subspan(pushed.consumed_bytes);
            }
        }
        if (!ready) check(assembly.finish(ready, diagnostic));
        if (!ready) failure(OOA_TRUNCATED, "end_of_input", 0);
        inspected = ooa::inspect_eac3_access_unit(ready->bytes);
    }
    if (inspected.error != ooa::Eac3Error::none)
        failure(OOA_CORRUPT, framing_error_name(inspected.error), inspected.byte_offset);
    return inspected.info;
}

} // namespace cli
