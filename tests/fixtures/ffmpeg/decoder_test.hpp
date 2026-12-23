// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dependent_frame.hpp"
#include "eac3_header.hpp"
#include "ffmpeg_eac3_decoder.hpp"

#include <stdexcept>
#include <string>

namespace eac3_test {

using Bytes = std::vector<std::uint8_t>;
using Decoder = ooa::FfmpegEac3Decoder;
using Status = ooa::Eac3DecodeStatus;
using Stage = ooa::Eac3DecodeStage;
using Type = ooa::Eac3StreamType;

inline void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

inline Bytes joined(Bytes first, const Bytes& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
}

// The worker accepts a full six-block AU. Each repetition is a distinct time group.
inline Bytes access_unit(const Bytes& group, unsigned blocks) {
    Bytes au;
    for (unsigned i = 0; i < 6; i += blocks)
        au.insert(au.end(), group.begin(), group.end());
    return au;
}

inline ooa::Eac3DecodeResult decode_au(Decoder& decoder, std::span<const std::uint8_t> au,
                                      std::uint64_t id = 0, std::uint64_t origin = 0) {
    auto result = decoder.decode(au, id, origin);
    if (!result) {
        const auto& d = result.diagnostic;
        throw std::runtime_error("decode failed at byte " + std::to_string(d.source_byte_offset) +
                                 ", status " + std::to_string(static_cast<int>(d.status)) +
                                 ", stage " + std::to_string(static_cast<int>(d.stage)) +
                                 ", detail " + std::to_string(d.detail));
    }
    require(result.accepted_bytes == au.size(), "complete AU consumption");
    return result;
}

inline ooa::Eac3DecodeDiagnostic reject(const Bytes& au, Status status) {
    Decoder decoder;
    const auto result = decoder.decode(au, 0, 0);
    require(result.diagnostic.status == status && result.accepted_bytes == 0 && result.frames.empty(),
            "rejected AU publishes neither PCM nor metadata");
    return result.diagnostic;
}

} // namespace eac3_test
