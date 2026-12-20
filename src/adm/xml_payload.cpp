// SPDX-License-Identifier: Apache-2.0
#include "xml_payload.hpp"
#include "bw64_source.hpp"

#ifdef OOA_HAVE_ZLIB
#include <zlib.h>

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#endif

namespace ooa::adm_detail {
namespace {

[[noreturn]] void over_limit(std::uint64_t offset) {
    throw Bw64Error(Bw64ErrorKind::resource_limit, offset, "decoded BW64 XML exceeds byte limit");
}

#ifdef OOA_HAVE_ZLIB
std::string gunzip(std::string& encoded, std::size_t limit, std::uint64_t offset) {
    z_stream stream{};
    const int init = inflateInit2(&stream, 16 + MAX_WBITS); // gzip wrapper only
    if (init != Z_OK) {
        const auto kind = init == Z_MEM_ERROR ? Bw64ErrorKind::resource_limit : Bw64ErrorKind::unsupported;
        throw Bw64Error(kind, offset, "could not initialize BW64 gzip decoder");
    }
    std::unique_ptr<z_stream, decltype(&inflateEnd)> cleanup(&stream, inflateEnd);
    std::array<char, 16384> buffer;
    std::string decoded;
    std::size_t consumed{};
    for (;;) {
        const auto input = std::min<std::size_t>(encoded.size() - consumed, std::numeric_limits<uInt>::max());
        stream.next_in = reinterpret_cast<Bytef*>(encoded.data() + consumed);
        stream.avail_in = static_cast<uInt>(input);
        // At the exact cap zlib still needs space to process the trailer or an empty member.
        const auto remaining = limit - decoded.size();
        const auto capacity = std::min(remaining, buffer.size() - 1) + 1;
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(capacity);
        const int status = inflate(&stream, Z_NO_FLUSH);
        if (status == Z_MEM_ERROR)
            throw Bw64Error(Bw64ErrorKind::resource_limit, offset, "BW64 gzip decoder ran out of memory");
        if (status != Z_OK && status != Z_STREAM_END)
            throw Bw64Error(Bw64ErrorKind::corrupt, offset, "invalid or truncated BW64 gzip payload");
        consumed += input - stream.avail_in;
        const auto produced = capacity - stream.avail_out;
        if (produced > remaining)
            over_limit(offset);
        decoded.append(buffer.data(), produced);
        if (status == Z_STREAM_END) {
            if (consumed == encoded.size())
                return decoded;
            // RFC 1952 §2.2 requires every remaining byte to belong to another member.
            if (inflateReset(&stream) != Z_OK)
                throw Bw64Error(Bw64ErrorKind::unsupported, offset, "could not reset BW64 gzip decoder");
        }
    }
}
#endif

} // namespace

std::string decode_xml_payload(std::string encoded, std::uint16_t format,
                               std::size_t limit, std::uint64_t offset) {
    if (format == 0) {
        if (encoded.size() > limit)
            over_limit(offset);
    } else if (format == 1) {
#ifdef OOA_HAVE_ZLIB
        encoded = gunzip(encoded, limit, offset);
#else
        throw Bw64Error(Bw64ErrorKind::unsupported, offset, "BW64 gzip support is disabled");
#endif
    } else {
        throw Bw64Error(Bw64ErrorKind::unsupported, offset, "unknown BW64 XML compression method");
    }
    if (encoded.empty())
        throw Bw64Error(Bw64ErrorKind::corrupt, offset, "empty BW64 XML payload");
    return encoded;
}

} // namespace ooa::adm_detail
