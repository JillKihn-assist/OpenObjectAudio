// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "media.hpp"
#include "../eac3_access_unit_probe.hpp"
#include <ooa/ooa.h>
extern "C" {
#include <libavutil/avstring.h>
}
#include <algorithm>
#include <new>
#include <string_view>
#include <vector>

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
// packet. Byte streams stop at the next primary syncframe header.
template <class Read, class Failure>
ooa::Eac3AccessUnitInfo first_programmes(bool mov, Read read, Failure failure) {
    auto packet = make_packet();
    ooa::Eac3AccessUnitResult inspected;
    if (mov) {
        if (!read(packet.get())) failure(OOA_TRUNCATED, "end_of_input", 0);
        inspected = ooa::inspect_eac3_access_unit({packet->data, static_cast<size_t>(packet->size)});
    } else {
        // One maximum-size syncframe beyond the AU bound suffices to
        // distinguish a following primary from an oversized current AU.
        constexpr auto limit = ooa::eac3_max_access_unit_bytes + 4096;
        std::vector<uint8_t> bytes;
        ooa::detail::Eac3AccessUnitProbe probe;
        for (;;) {
            const bool end = !read(packet.get());
            if (!end) {
                const auto count = std::min<size_t>(packet->size, limit - bytes.size());
                try {
                    bytes.insert(bytes.end(), packet->data, packet->data + count);
                } catch (const std::bad_alloc &) {
                    failure(OOA_OUT_OF_MEMORY, "out_of_memory", probe.offset);
                }
            }
            const auto status = probe.scan(bytes, end);
            if (status == OOA_NEED_INPUT) continue;
            if (status == OOA_LIMIT_EXCEEDED) failure(status, "limit_exceeded", probe.offset);
            if (status != OOA_OK) failure(status, framing_error_name(probe.error), probe.offset);
            inspected = ooa::inspect_eac3_access_unit(std::span(bytes).first(probe.offset));
            break;
        }
    }
    if (inspected.error != ooa::Eac3Error::none)
        failure(OOA_CORRUPT, framing_error_name(inspected.error), inspected.byte_offset);
    return inspected.info;
}

} // namespace cli
