// SPDX-License-Identifier: Apache-2.0
#include "bw64_source.hpp"
#include "xml_payload.hpp"

#include <iostream>
#include <utility>

namespace {

using namespace ooa::adm_detail;
using namespace std::string_literals;

constexpr std::uint64_t offset = 0x1'0000'00fa;

void check(bool condition, const char* expression, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
}
#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__, __LINE__)

bool rejects(std::string bytes, std::uint16_t format, std::size_t limit, Bw64ErrorKind kind) {
    try {
        decode_xml_payload(std::move(bytes), format, limit, offset);
    } catch (const Bw64Error& error) {
        return error.kind == kind && error.offset == offset;
    }
    return false;
}

void payloads() {
    using enum Bw64ErrorKind;
    const std::string xml = "<frame/>";
    CHECK(decode_xml_payload(xml, 0, xml.size(), offset) == xml);
    CHECK(rejects(xml, 0, xml.size() - 1, resource_limit));
    CHECK(rejects("", 0, 8, corrupt));
    CHECK(rejects(xml, 2, 8, unsupported));

    // Python gzip.compress(data, mtime=0) on "<frame/>", empty bytes and 65536 spaces.
    const auto frame = "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\xb3\x49\x2b\x4a\xcc\x4d"
                       "\xd5\xb7\x03\x00\x60\x11\xb3\xe9\x08\x00\x00\x00"s;
#ifdef OOA_HAVE_ZLIB
    const auto empty = "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\x03\x00\x00\x00\x00\x00"
                       "\x00\x00\x00\x00"s;
    const auto spaces = "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\xed\xc1\x81\x00\x00\x00"
                        "\x00\x80\x20\x95\xfd\x29\x17\xa9\x0a"s + std::string(63, '\0') +
                        "\x6a\x94\x19\x2c\xb4\x00\x00\x01\x00"s;
    const auto padded = std::string(65536, ' ') + xml;
    CHECK(decode_xml_payload(frame, 1, xml.size(), offset) == xml);
    CHECK(decode_xml_payload(spaces + frame + empty, 1, padded.size(), offset) == padded);
    CHECK(rejects(spaces + frame, 1, padded.size() - 1, resource_limit));
    CHECK(rejects(spaces, 1, 16, resource_limit));
    CHECK(rejects(frame, 1, 0, resource_limit));
    CHECK(rejects("", 1, 8, corrupt));
    CHECK(rejects(empty, 1, 8, corrupt));
    CHECK(rejects("\x78\x9c\xb3\x49\x2b\x4a\xcc\x4d\xd5\xb7\x03\x00\x0c\xc2\x02\xb5"s, 1, 8, corrupt));
    CHECK(rejects(frame + '\0', 1, 8, corrupt));
    CHECK(rejects(frame + "junk", 1, 8, corrupt));
    CHECK(rejects(frame + empty.substr(0, 5), 1, 8, corrupt));
    CHECK(rejects(frame.substr(0, frame.size() - 1), 1, 8, corrupt));
    auto bad_crc = frame;
    bad_crc[frame.size() - 8] ^= 1;
    CHECK(rejects(spaces + bad_crc, 1, padded.size(), corrupt));
    auto bad_size = frame;
    bad_size.back() ^= 1;
    CHECK(rejects(bad_size, 1, xml.size(), corrupt));
#else
    CHECK(rejects(frame, 1, 8, unsupported));
#endif
}

} // namespace

int main() try {
    payloads();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
