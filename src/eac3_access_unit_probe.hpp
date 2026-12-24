// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/eac3_access_unit.hpp>
#include <ooa/ooa.h>

namespace ooa::detail {

inline ooa_status framing_status(Eac3Error error) noexcept {
    if (error == Eac3Error::truncated_header || error == Eac3Error::truncated_frame) return OOA_TRUNCATED;
    if (error == Eac3Error::unsupported_bitstream_id) return OOA_UNSUPPORTED;
    return OOA_CORRUPT;
}

// Supply a growing prefix. After NEED_INPUT only the unfinished syncframe
// is revisited. On OK, inspect the first offset bytes as one complete AU.
struct Eac3AccessUnitProbe {
    std::size_t offset{};
    unsigned blocks{};
    Eac3Error error{};

    ooa_status scan(std::span<const std::uint8_t> bytes, bool at_end) noexcept {
        while (offset < bytes.size()) {
            const auto [status, header] = parse_eac3_syncframe_header(bytes.subspan(offset));
            if (status != Eac3Error::none) {
                if (!at_end && status == Eac3Error::truncated_header) return OOA_NEED_INPUT;
                error = status;
                return framing_status(error);
            }
            // After six blocks, the next primary header alone proves the
            // boundary. Any other syncframe still belongs to this AU.
            const bool primary = header.stream_type != Eac3StreamType::dependent && header.substream_id == 0;
            if (primary && blocks == 6) return OOA_OK;
            if (header.frame_bytes > bytes.size() - offset) {
                if (!at_end) return OOA_NEED_INPUT;
                error = Eac3Error::truncated_frame;
                return OOA_TRUNCATED;
            }
            if (!primary && !offset) {
                error = Eac3Error::invalid_substream_order;
                return OOA_CORRUPT;
            }
            if (primary && (blocks += header.audio_blocks) > 6) {
                error = Eac3Error::invalid_block_count;
                return OOA_CORRUPT;
            }
            if (offset + header.frame_bytes > eac3_max_access_unit_bytes) return OOA_LIMIT_EXCEEDED;
            offset += header.frame_bytes;
        }
        if (!at_end) return OOA_NEED_INPUT;
        if (blocks == 6) return OOA_OK;
        error = offset ? Eac3Error::invalid_block_count : Eac3Error::end_of_input;
        return OOA_TRUNCATED;
    }
};

} // namespace ooa::detail
