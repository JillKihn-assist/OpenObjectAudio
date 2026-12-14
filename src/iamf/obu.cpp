// SPDX-License-Identifier: Apache-2.0
// IAMF OBU framing (IAMF v2.0.0 section 3.2), shared by IamfReader,
// describe_iamf() and the CLI's format detection. Every read is bounded by
// its span.
#include "obu.hpp"

#include <algorithm>

namespace ooa::iamf_detail {

std::optional<std::uint64_t> read_leb128(std::span<const std::uint8_t> bytes, std::size_t& i) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 56; shift += 7) {
        if (i >= bytes.size()) return std::nullopt;
        const auto byte = bytes[i++];
        value |= std::uint64_t(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return value;
    }
    return std::nullopt;
}

Framing frame_obu(std::span<const std::uint8_t> bytes, Obu& obu) {
    if (bytes.empty()) return Framing::need_more;
    obu.type = bytes[0] >> 3;
    obu.flags = bytes[0] & 0x07;
    std::uint64_t size = 0;
    std::size_t i = 1;
    for (unsigned shift = 0;; shift += 7, ++i) {
        if (i >= bytes.size()) return Framing::need_more;
        if (i > 8) return Framing::invalid_size;
        size |= std::uint64_t(bytes[i] & 0x7f) << shift;
        if (!(bytes[i] & 0x80)) break;
    }
    obu.header = i + 1;
    if (size + obu.header > obu_max_size) return Framing::too_large;
    obu.payload = static_cast<std::size_t>(size);
    if (bytes.size() - obu.header < obu.payload) return Framing::need_more;
    const auto within = bytes.first(obu.size());
    std::size_t at = obu.header;
    obu.trim = {};
    if (audio_frame(obu.type) && (bytes[0] & 0x02)) {
        const auto end = read_leb128(within, at);
        const auto start = read_leb128(within, at);
        if (!end || !start) return Framing::invalid_header;
        obu.trim = {*start, *end};
    }
    if (bytes[0] & 0x01) {
        const auto extension = read_leb128(within, at);
        if (!extension || *extension > within.size() - at) return Framing::invalid_header;
        at += static_cast<std::size_t>(*extension);
    }
    obu.body = at;
    return Framing::complete;
}

SequenceStart sequence_start(std::span<const std::uint8_t> bytes) {
    if (bytes.empty()) return SequenceStart::need_more;
    if (bytes[0] >> 3 != obu_sequence_header) return SequenceStart::other;
    Obu obu;
    switch (frame_obu(bytes, obu)) {
    case Framing::complete:
        return ia_code(bytes.subspan(obu.body, obu.size() - obu.body)) ? SequenceStart::iamf : SequenceStart::other;
    case Framing::need_more:
        break;
    default:
        return SequenceStart::other;
    }
    // The OBU is incomplete. Once its size is known, what is present must
    // agree with the extension header and the start of ia_code.
    if (obu.header == 0) return SequenceStart::need_more;
    const auto within = bytes.first(std::min(bytes.size(), obu.size()));
    std::size_t at = obu.header;
    if (bytes[0] & 0x01) {
        const auto extension = read_leb128(within, at);
        if (!extension) return within.size() - obu.header < 8 ? SequenceStart::need_more : SequenceStart::other;
        if (*extension > obu.size() - at) return SequenceStart::other;
        at += static_cast<std::size_t>(*extension);
    }
    if (at >= within.size()) return SequenceStart::need_more;
    const auto present = within.subspan(at, std::min<std::size_t>(within.size() - at, 4));
    return std::equal(present.begin(), present.end(), "iamf") ? SequenceStart::need_more : SequenceStart::other;
}

} // namespace ooa::iamf_detail
