// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_probe.hpp>

#include <array>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Self-authored TS 103 190-1 version 0. One mono presentation, one
// eight-byte substream, SIMPLE/ASF long window with zero coded bands.
// The two CRCs are polynomial long-division remainders of
// (size field || raw frame || 16 zero bits) divided by 0x18005.
constexpr std::uint8_t plain[]{
    0xac, 0x40, 0x00, 0x10, 0x00, 0x14, 0xf4, 0x00, 0x00, 0x20, 0xc0, 0x40,
    0x00, 0x06, 0x20, 0x00, 0x00, 0xb8, 0x01, 0x00};
constexpr std::uint8_t protected_frame[]{
    0xac, 0x41, 0x00, 0x10, 0x00, 0x24, 0xf4, 0x00, 0x00, 0x20, 0xc0, 0x40,
    0x00, 0x06, 0x20, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x87, 0xb4};
constexpr std::uint8_t extended[]{
    0xac, 0x41, 0xff, 0xff, 0x00, 0x00, 0x10, 0x3f, 0xcb, 0x1b, 0xa0, 0x00, 0x04, 0x18, 0x08,
    0x00, 0x06, 0x20, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x37, 0xc4};

void reject(Bytes bytes) {
    const auto result = probe_ac4_frame(bytes, true);
    CHECK(result.status == Ac4Status::error && !result.error.empty());
    CHECK(result.consumed_bytes == 0 && result.required_bytes == 0);
}

Ac4Frame complete(Bytes bytes) {
    const auto result = probe_ac4_frame(bytes);
    CHECK(result.status == Ac4Status::frame_ready && result.error.empty());
    CHECK(result.consumed_bytes == bytes.size() && result.frame.byte_count == bytes.size());
    return result.frame;
}

void incremental() {
    std::vector<std::uint8_t> stream;
    for (const auto frame : {Bytes(plain), Bytes(protected_frame), Bytes(extended)}) {
        for (std::size_t n = 0; n < frame.size(); ++n) {
            const auto prefix = frame.first(n);
            const auto result = probe_ac4_frame(prefix);
            CHECK(result.status == Ac4Status::need_input && result.consumed_bytes == 0);
            CHECK(result.required_bytes > n && result.required_bytes <= frame.size());
            if (n) reject(prefix);
        }
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    // Keep the last frame incomplete. A valid first frame still consumes exactly its own bytes.
    stream.pop_back();
    Bytes remaining(stream);
    for (unsigned seq : {1U, 2U}) {
        const auto result = probe_ac4_frame(remaining, true);
        CHECK(result.status == Ac4Status::frame_ready);
        CHECK(result.consumed_bytes == (seq == 1 ? sizeof(plain) : sizeof(protected_frame)));
        const auto& frame = result.frame;
        CHECK(frame.byte_count == result.consumed_bytes && frame.raw_frame_bytes == 16);
        CHECK(frame.crc_present == (seq == 2));
        CHECK(frame.bitstream_version == 0 && frame.sequence_counter == seq);
        CHECK(frame.sample_rate == 48000 && frame.frame_rate_index == 3);
        CHECK(frame.frame_rate_num == 30000 && frame.frame_rate_den == 1001);
        CHECK(frame.iframe_global && frame.presentations == 1 && frame.payload_base == 0);
        remaining = remaining.subspan(result.consumed_bytes);
    }
    reject(remaining);
    const auto frame = complete(extended); // wait_frames = 3 followed by two more bits.
    CHECK(frame.sequence_counter == 1020 && frame.sample_rate == 44100 && frame.frame_rate_index == 13);
    CHECK(frame.frame_rate_num == 11025 && frame.frame_rate_den == 512);
    CHECK(frame.iframe_global && frame.presentations == 1 && frame.crc_present);
    CHECK(probe_ac4_frame({}, true).status == Ac4Status::end);
}

void toc() {
    // Signalled wait_frames = 0, six presentation IDs sharing one mono
    // substream. Both count (2 + 4) and offset (32 + 9) use two groups.
    std::vector<std::uint8_t> multi{
        0xac, 0x40, 0x00, 0x4f, 0x00, 0x08, 0xa5, 0x23, 0xf1, 0x28, 0x40, 0x00, 0x08, 0x42,
        0x80, 0x00, 0x42, 0x18, 0x00, 0x02, 0x10, 0xe0, 0x00, 0x10, 0x84, 0x80, 0x00, 0x10,
        0x84, 0xa0, 0x00, 0x10, 0x60, 0x20};
    multi.insert(multi.end(), 41, 0);
    const auto audio = Bytes(plain).last(8);
    multi.insert(multi.end(), audio.begin(), audio.end());
    const auto frame = complete(multi);
    CHECK(frame.sequence_counter == 0 && frame.frame_rate_num == 30 && frame.frame_rate_den == 1);
    CHECK(frame.presentations == 6 && frame.payload_base == 41);

    // Zero presentations. Exercise each defined clock without relying on audio decoding.
    std::uint8_t empty[]{0xac, 0x40, 0x00, 0x06, 0x40, 0x07, 0x41, 0x80, 0x10, 0x00};
    constexpr std::array<unsigned, 14> fps{24, 24, 25, 30, 30, 48, 48, 50, 60, 60, 100, 120, 120, 0};
    for (unsigned i = 0; i < fps.size(); ++i) {
        empty[5] = static_cast<std::uint8_t>(4 | (i >> 2));
        empty[6] = static_cast<std::uint8_t>(((i & 3) << 6) | 1);
        const auto current = complete(empty);
        CHECK(current.bitstream_version == 1 && current.presentations == 0 && !current.iframe_global);
        CHECK(current.frame_rate_index == i && current.sample_rate == 48000);
        const bool fractional = i == 0 || i == 3 || i == 5 || i == 8 || i == 11;
        CHECK(current.frame_rate_num == (i == 13 ? 375 : fps[i] * (fractional ? 1000 : 1)));
        CHECK(current.frame_rate_den == (i == 13 ? 16U : fractional ? 1001U : 1U));
    }
    const std::uint8_t v2[]{0xac, 0x40, 0x00, 0x06, 0x80, 0x07, 0x40, 0xc0, 0x08, 0x00};
    CHECK(complete(v2).bitstream_version == 2);
}

void boundaries() {
    // A 24-bit raw size larger than any short size, with trailing fill_area.
    std::vector<std::uint8_t> large{0xac, 0x40, 0xff, 0xff, 0x01, 0x00, 0x00};
    const auto raw = Bytes(plain).subspan(4);
    large.insert(large.end(), raw.begin(), raw.end());
    CHECK(probe_ac4_frame(large).required_bytes == 65536 + 7);
    large.resize(65536 + 7);
    CHECK(complete(large).raw_frame_bytes == 65536);
    constexpr std::uint8_t largest[]{0xac, 0x41, 0xff, 0xff, 0xff, 0xff, 0xff};
    CHECK(probe_ac4_frame(largest).required_bytes == 0xffffff + 9);
    reject(largest);

    for (const auto source : {Bytes(protected_frame), Bytes(extended)}) {
        for (std::size_t i = 2; i < source.size(); ++i) {
            std::vector<std::uint8_t> changed(source.begin(), source.end());
            changed[i] ^= 1;
            reject(changed);
        }
    }
    constexpr std::uint8_t no_raw[]{0xac, 0x40, 0, 0};
    reject(no_raw);
    auto invalid = std::to_array(plain);
    invalid[1] = 0x42;
    reject(invalid);
    invalid = std::to_array(plain);
    invalid[4] = 0xc0; // Version escape announces a version above 2.
    reject(invalid);
    invalid[4] = 0x3f;
    invalid[5] = 0xd4; // Sequence 1021.
    reject(invalid);
    invalid[4] = 0;
    invalid[5] = 0x10; // 44.1 kHz with index 3.
    reject(invalid);
    invalid[5] = 0x17;
    for (const auto reserved : {0xb4, 0xf4}) {
        invalid[6] = static_cast<std::uint8_t>(reserved);
        reject(invalid);
    }
    // Extra input cannot supply bits to a TOC truncated by its declared raw size.
    invalid = std::to_array(plain);
    invalid[3] = 2;
    CHECK(probe_ac4_frame(invalid).status == Ac4Status::error);
    invalid[3] = 4;
    reject(invalid); // Single presentation cannot fit.
    invalid[5] = 0x07;
    invalid[6] = 0x47;
    invalid[7] = 0xff;
    reject(invalid); // Unterminated payload_base extension.
    invalid[7] = 0xc0;
    reject(invalid); // Offset beyond raw frame.
    invalid[6] = 0x4f;
    invalid[7] = 0xff;
    reject(invalid); // Unterminated presentation count.
    invalid[3] = 16;
    for (std::size_t i = 7; i < invalid.size(); ++i) invalid[i] = 0xff;
    reject(invalid); // Oversized presentation count.
}
} // namespace

int main() try {
    incremental();
    toc();
    boundaries();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
